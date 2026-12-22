# Plan rozwoju jądra SzpontOS

> Kolejne etapy opisuje [Modernizacja jądra SzpontOS](modernizacja-jadra.md). Nowy plan uwzględnia postępy w obsłudze Ext2, instalację na dysku i akcelerację GPU.

Punktem wyjścia jest `main` w rewizji `e4a5046`. **Pierwszy cel to trwały katalog `/home` na dysku Ext2.** Użytkownik zapisuje dokument w SzpontEdit, zmienia motyw pulpitu, wyłącza system i po ponownym uruchomieniu odzyskuje oba pliki. Start z samego ISO nadal działa w trybie ulotnym.

## Co zmieniło się po aktualizacji

Jądro ma już [liczniki odniesień do ramek](../kernel/src/mm/pmm.c#L259), [COW przy `fork()`](../kernel/src/mm/vmm.c#L524), [osobne mapowania `memfd`](../kernel/src/fs/memfd.c#L279) i [kolejki oczekujących](../kernel/src/sched/waitqueue.c#L127). Stos USB obsługuje też koncentratory, OHCI i UHCI. Te mechanizmy są punktem wyjścia do dalszych prac.

Poniższe wyniki pochodzą z diagnostycznego ISO z jądrem, libc, `init`, powłoką na COM1 i wybranymi narzędziami. Testy wykonano w QEMU 10.0.2 na `q35` z 512 MiB RAM. Scenariusz graficzny jest kryterium odbioru przyszłego wydania.

| Próba na `e4a5046` | Wynik | Wniosek |
|---|---|---|
| `compattest` na 4 CPU | 127 sprawdzeń zaliczonych, w tym `memfd` przez `fork()` i `SCM_RIGHTS` | Zachować ten przypadek przy zmianach pamięci |
| `unixtest`, `tmpfstest` na 1 CPU i `shmtest` na 4 CPU | 35/35 w `unixtest`, pozostałe dwa programy zwróciły 0 | Działają podstawowe operacje w RAM i SysV SHM |
| `epolltest` na 1 i 4 CPU | Druga próba `epoll_wait(..., 0)` zwraca to samo zdarzenie `EPOLLET` po jednym zapisie | Potrzebna kolejka gotowych zdarzeń |
| Dodatkowy test `mmap` na 1 i 4 CPU | Zapis nie dociera do drugiego mapowania pliku TmpFS ani do rodzica po `fork()` dla anonimowego `MAP_SHARED`. Próba kontrolna `MAP_PRIVATE` przechodzi | Współdzielenie trzeba rozszerzyć poza `memfd` |
| Ext2 z `mke2fs`, 48 MiB na AHCI, 4 CPU | `ls /mnt` działa, `touch` i `mkdir` zwracają 1. AHCI raportuje 1024 MiB, `df` pokazuje 32 MiB na `hda` | Oddzielnie naprawić geometrię dysku, statystyki VFS i zapis |
| Bez dysku danych i bez karty sieciowej | `mount` pokazuje `/dev/hda`, `ifconfig` pokazuje aktywne `eth0` | Narzędzia muszą pobierać stan z jądra |

## Kolejność prac

| Priorytet | Zadania | Zależności | Rezultat |
|---|---|---|---|
| P0 | T0, D1–D5 | Kolejno od T0 | Trwały `/home` na istniejącym ATA lub AHCI |
| P1 | E1, E2 | T0, następnie E1 przed E2 | Poprawne zdarzenia i niezależne konsole |
| P1 | M1, M2 | T0 dla M1, M1 i D4 dla M2 | Wspólne strony w RAM i spójne mapowania plików na dysku |
| P2 | H1–H4 | D1–D2 dla sterowników, D5 do testu trwałości | Partycje, VirtIO Block, NVMe i pendrive'y |
| P2 | S1–S2, N1–N2 | T0 dla S1, S2 i N1. N2 po N1, E1 i S1 | Timery, statystyki SMP, konfiguracja sieci i niezawodny TCP |

Prace E1 i M1 można rozpocząć równolegle z obsługą dysku. W pierwszym wydaniu wystarczy surowy obraz Ext2 na AHCI. Dzięki temu test trwałości można wykonać przed wdrożeniem partycji i nowych sterowników.

## P0 — trwały katalog domowy

### T0. Powtarzalne testy jądra

- [ ] Naprawić [test VMM](../scripts/tests/vmm_regression.c#L56). Po zmianach brakuje przy linkowaniu funkcji PMM, SMP i IOAPIC. Użyć produkcyjnego liczenia odniesień. Sprawdzić wspólną ramkę po `fork()`, oddzielną po zapisie, zwolnienie ostatniej referencji i wycofanie nieudanego klonowania. Testy międzyprocesorowego unieważniania TLB uruchamiać w QEMU.
- [ ] Zaktualizować [test PS/2](../scripts/tests/ps2_regression.c#L28) do `keyboard_handle_incoming_byte()` i dwuargumentowego `keyboard_configure_aux()`. Uruchamiać oba zestawy hostowe niezależnie, aby jeden błąd kompilacji nie ukrywał drugiego.
- [ ] Dodać cele `make iso-cli` i `make check-kernel`. Obecne [`run-cli`](../mk/qemu.mk#L32) wymaga pełnego ISO. Nowy profil buduje oddzielny katalog wynikowy z libc, `init`, `sh`, narzędziami i testami bez zależności od X11. Walidator obrazu sprawdza pliki wymagane przez wybrany profil. Testy zbierają kody wyjścia programów, log COM1 i czas do uruchomienia powłoki.
- [ ] Zastąpić ręczne pakowanie metadanych w [generatorze Ext2](../scripts/make_ext2_disk.py#L99) wywołaniem `mke2fs -t ext2 -d` z jawnym zestawem obsługiwanych cech. Obecnie deskryptor grupy zajmuje w generatorze 18 bajtów, a [na dysku 32](../kernel/include/fs/ext2.h#L85). `dumpe2fs -g` wskazał blok 519766016 poza obrazem 32768 bloków. Zachować przykładowe pliki i dodać katalogi domowe z poprawnymi UID, GID i trybami.

**Odbiór.** Na świeżej kopii repozytorium testy hostowe przechodzą, obraz CLI uruchamia się z dyskiem i bez niego na 1 i 4 CPU, a `e2fsck -fn` zwraca 0 dla obrazów 32 i 48 MiB. Przypadki `EPOLLET` i `MAP_SHARED` mają osobne wyniki do czasu wdrożenia E1 i M1.

### D1. Wspólna warstwa urządzeń blokowych

- [ ] Wydzielić rejestr z [ata.c](../kernel/src/drivers/ata.c#L9) do `kernel/src/drivers/block.c`. Inicjalizować go raz w [main.c](../kernel/src/main.c#L248) przed wykrywaniem dysków. Rejestracja publikuje urządzenie w DevFS i SysFS, wycofując wpis przy błędzie. Zastąpić osobne wywołanie `devfs_register_block_device()` w ATA wspólną ścieżką dla wszystkich sterowników.
- [ ] Rozszerzyć [block_device_t](../kernel/include/drivers/block.h) o tryb tylko do odczytu, limit transferu, obsługę opróżniania pamięci podręcznej urządzenia i referencje. Wspólny interfejs sprawdza zakres LBA i dzieli duże żądania. ATA i AHCI korzystają z tego samego kontraktu.
- [ ] W [AHCI](../kernel/src/drivers/ahci.c#L336) wykonać `IDENTIFY DEVICE`, odczytać pojemność i rozmiar sektora logicznego. Uwzględnić rozmiar sektora w DMA i w odczycie superbloku pod przesunięciem 1024 bajtów. Dla nieobsługiwanej geometrii zwrócić błąd. Szeregować operacje na używanym obecnie slocie 0 osobno dla każdego portu.

**Odbiór.** Uruchomić bez dysku, z ATA, z AHCI i z dwoma dyskami różnej wielkości. Sprawdzić nazwy, liczbę sektorów, ostatni sektor i odrzucenie żądania poza końcem. Sprawdzić, że każdy dysk pojawia się raz w `/dev`.

### D2. Zapis buforów i obsługa błędów I/O

- [ ] W [bcache](../kernel/src/fs/bcache.c#L136) zarezerwować bufor i oznaczyć trwające I/O pod krótką blokadą. Zwolnić blokadę przed wywołaniem sterownika. Drugie żądanie tego samego bloku czeka na zakończenie operacji. Po wybudzeniu ponownie sprawdza stan. Zachować jedną kopię bloku i oznaczenia zmian dokonanych w trakcie zapisu.
- [ ] Zmienić `bflush()` na operację zwracającą wynik. Przy błędzie zapisu zachować dane i znacznik `dirty`, także podczas usuwania z LRU. Przekazać błąd przez `ext2_write_inode()`, [fsync i fdatasync](../kernel/src/syscall/syscall.c#L3136) oraz odmontowanie. Po zapisie danych i metadanych wykonać sprzętowy flush, gdy wymaga tego urządzenie.
- [ ] Uwzględnić kolejność startu. Obecnie [pierwsze montowanie](../kernel/src/main.c#L261) poprzedza `sched_start()`. Do przeniesienia montowania do `rc` w D5 zachować ograniczoną czasowo obsługę wczesnego I/O. Po starcie planisty używać kolejek oczekujących i sygnalizować zakończenie operacji z obsługi przerwania.

**Odbiór.** Dwa wątki czytają i modyfikują wspólny blok. Wymusić błąd zapisu przez QEMU `blkdebug` i sprawdzić `EIO` z `fsync`, zachowanie danych do ponowienia oraz brak zakleszczenia po wyczerpaniu buforów.

### D3. Montowania i statystyki VFS

- [ ] Rozszerzyć [wpis montowania](../kernel/src/fs/vfs.c#L14) o źródło, typ, opcje, korzeń, referencje i operacje `statfs`, synchronizacji oraz odmontowania. Przy wyszukiwaniu wybrać najdłuższe dopasowanie całych elementów ścieżki. Otwarty plik zachowuje odwołanie do swojego montowania także po zmianie nazwy.
- [ ] Zastąpić rozpoznawanie prefiksu `/mnt` w [statfs](../kernel/src/syscall/syscall.c#L2718) i odwołanie do `/` w `fstatfs` wspólną operacją na właściwym systemie plików. [ProcFS](../kernel/src/fs/procfs.c#L221), `mount` i `df` mają korzystać z tych samych danych. Rozróżnić pojemność nośnika od przestrzeni dostępnej na pliki.
- [ ] Dodać `mount(2)` i `umount2(2)` z numerami x86_64 165 i 166 oraz wywołania w libc. Obsłużyć `EBUSY` przy aktywnych plikach, mapowaniach, katalogach roboczych i montowaniach podrzędnych. Zwracać `EXDEV` przy `rename` i `link` między montowaniami. Do ukończenia D4 montować Ext2 tylko do odczytu i zwracać `EROFS` także przy `chmod`, `chown` i `O_TRUNC`.

**Odbiór.** Przy braku dysku `mount` i `df` pomijają Ext2. Dwa woluminy o różnych pojemnościach dają właściwe `statfs` i `fstatfs`. Sprawdzić zagnieżdżone montowania oraz odmontowanie przed i po zamknięciu ostatniego pliku.

### D4. Ext2 z zapisem

1. **Spójny stan pliku.** Zastąpić [kopiowanie i-węzła przy każdym wyszukaniu](../kernel/src/fs/ext2.c#L208) wspólnym obiektem identyfikowanym przez system plików i numer i-węzła. Osobno przechowywać nazwę w katalogu. Zweryfikować grupy, bitmapy, tablice i-węzłów i obsługiwane cechy przed dopuszczeniem zapisu.
2. **Alokacja i zawartość.** Dodać przydział i zwalnianie i-węzłów i bloków, aktualizację liczników grup i superbloku oraz zerowanie nowych bloków. Rozróżniać dziurę w pliku, błąd I/O i przekroczenie limitu. Obsłużyć bloki bezpośrednie, pojedynczo i podwójnie pośrednie, `write`, `pwrite`, `truncate`, `O_APPEND` i częściowy zapis przy `ENOSPC`. Dla większych plików jawnie zwracać `EFBIG` do czasu obsługi kolejnego poziomu.
3. **Katalogi.** Dodać `create`, `mkdir`, `unlink`, `rmdir`, `rename` z zastąpieniem celu oraz dowiązania. Pilnować `.` i `..`, liczby dowiązań i życia otwartego pliku po `unlink`. Serializować zmiany katalogów w stałej kolejności. Wycofywać niezatwierdzone przydziały po błędzie. Emitować zdarzenia `inotify` po udanej zmianie przez istniejące ścieżki VFS.
4. **Trwałość.** Podłączyć synchronizację pliku i katalogu. Propagować błędy `truncate` przez [sys_open](../kernel/src/syscall/syscall.c#L414). Oznaczać wolumin jako czysty dopiero po udanej synchronizacji i odmontowaniu. Ext2 bez dziennika wymaga sprawdzenia po przerwanym zapisie.

**Odbiór.** Dla bloków 1 i 4 KiB przetestować przejście przez oba poziomy pośrednie, plik 2 MiB, wiele grup, pełny wolumin i dwa deskryptory tego samego pliku. Przy bloku 4 KiB test podwójnego pośrednictwa musi przekroczyć 1036 bloków. Po czystym odmontowaniu sprawdzić treść niezależnie przez `debugfs` i spójność przez `e2fsck -fn`.

### D5. Trwały profil użytkownika

- [ ] Dodać opcjonalny wpis `/etc/fstab` dla `/home` i wykonać montowanie przez `mount -a` w [01_mountcritlocal](../userland/skeleton/etc/rc.d/01_mountcritlocal) przed logowaniem. Wycofać automatyczne zajmowanie pierwszego dysku pod `/mnt` w jądrze. Dla profilu live bez wybranego dysku użyć katalogu z initramfs. Przy błędzie skonfigurowanego montowania wyraźnie zgłosić tryb ulotny.
- [ ] Oddzielić obraz wzorcowy od danych użytkownika. Tworzyć początkową strukturę katalogów tylko na nowym woluminie. [Launcher QEMU](../scripts/run_qemu.sh#L107) powinien przyjmować ścieżkę dysku poza `build/` i zachować blokadę wyłącznego zapisu. Nowa kompilacja ISO i `make clean` muszą zachować wybrany dysk.
- [ ] Dodać test dwóch uruchomień z tą samą zapisywalną kopią obrazu bez `snapshot=on`. Odtworzyć zapis z [SzpontEdit](../userland/szpontapps/szpontedit.cpp#L48) i [Ustawień](../userland/lib/libszpontui/src/Theme/Theme.cpp#L452) przez `mkstemp → write → fsync → close → rename`. Dla gwarancji trwałości nazwy po `rename` zsynchronizować też katalog nadrzędny. Przy zamykaniu systemu odmontować `/home` po zakończeniu sesji.

**Odbiór wydania.** Po ponownym uruchomieniu sprawdzić bajty dokumentu, właściciela, tryb i zawartość `~/.config/szpontos/appearance.conf`. Rozszerzyć [test pulpitu](../scripts/test_desktop.py#L153) o ponowny start z dyskiem i odczyt motywu oraz dokumentu bez ponownego ich zapisywania. Dodatkowo uruchomić ISO bez dysku.

## P1 — zdarzenia i pamięć współdzielona

### E1. Jedno źródło gotowości dla `poll`, `select`, `epoll` i `kqueue`

- [ ] Dodać metodę `poll` do [vfs_ops_t](../kernel/include/fs/vfs.h#L58). Przenosić rozpoznawanie gotowości z [vfs_poll_node](../kernel/src/syscall/syscall.c#L3459) do potoków, gniazd, PTY, evdev, DRM i deskryptorów zdarzeń. Rejestracja oczekiwania musi poprzedzać ponowne sprawdzenie stanu. Wybudzenia identyfikują konkretne źródło i maskę zdarzeń. Kolizja w tablicy kolejek nie może tworzyć nowego zdarzenia ET.
- [ ] W [epoll.c](../kernel/src/fs/epoll.c#L312) utrzymywać osobno listę subskrypcji i kolejkę gotowych wpisów. Przy `ADD` sprawdzić już dostępne dane. Po dostarczeniu zdarzenia LT ponownie sprawdzić gotowy wpis, ET czeka na kolejne zgłoszenie źródła, a `ONESHOT` na `MOD`. Zachować zgłoszenia napływające podczas kopiowania wyniku. Samo porównanie dwóch masek w `epoll_wait` zgubi opróżnienie i ponowne napełnienie potoku między wywołaniami.
- [ ] Identyfikować rejestrację przez numer i obiekt otwartego pliku. Obsłużyć `dup`, ponowne użycie numeru, zamknięcie ostatniej kopii, `EPOLLEXCLUSIVE` i tymczasową maskę sygnałów `epoll_pwait`. Przenieść [kqueue](../kernel/src/kernel/kqueue.c#L301) na te same powiadomienia. Odpytywanie sprzętu przy wejściu do operacji sieciowej pozostawić zgodnie z wymaganiami sterowników.

**Odbiór.** Rozszerzyć [epolltest](../userland/bin/epolltest.c#L71) o ponowny zapis po opróżnieniu, `ONESHOT`, `HUP`, ponowne użycie numeru fd i równoległe `close`. Sprawdzić budzenie dla `timerfd`, `eventfd` i `signalfd` z nieskończonym czasem oczekiwania oraz dla 64 deskryptorów, ponad obecny [limit 16](../kernel/include/sched/waitqueue.h#L29). Test nadzoruje zewnętrzny limit czasu.

### E2. Oddzielne terminale i wejście szeregowe

[Sterownik konsoli](../kernel/src/drivers/tty.c#L140) oraz [DevFS dla `/dev/serial`](../kernel/src/fs/devfs.c#L81) pobierają znaki z COM1. Wprowadzić obiekt terminala z własnym buforem, `termios`, kolejką oczekujących i grupą pierwszoplanową. Ustalić jednego odbiorcę COM1. Konsola graficzna dostaje klawiaturę, port szeregowy własne wejście, a `/dev/tty` wskazuje terminal sterujący procesu. `Ctrl+C`, `Ctrl+Z` i `Ctrl+\` trafiają wyłącznie do grupy pierwszoplanowej danego terminala.

**Odbiór.** Włączyć obie sesje w `/etc/ttys`. Równocześnie wysłać różne, numerowane wiersze przez COM1 i klawiaturę QEMU. Każda sesja ma otrzymać dokładnie własne wiersze, bez utraty i zamiany znaków. Powtórzyć z `ptytest` i działającym pulpitem.

### M1. Wspólne strony dla pamięci anonimowej i TmpFS

- [ ] Dodać rejestr obszarów do przestrzeni adresowej. Dla każdego zakresu przechowywać granice, ochronę, rodzaj mapowania, przesunięcie i referencję do obiektu. `CLONE_VM` korzysta z tego samego rejestru. `fork()` zachowuje wspólne obiekty, a prywatne strony korzystają z istniejącego COW.
- [ ] Wyodrębnić zarządzanie stronami z [memfd_obj_t](../kernel/include/fs/memfd.h#L26). Użyć go dla `MAP_SHARED | MAP_ANONYMOUS` i danych TmpFS. `read`, `write`, `truncate` i mapowania tego samego i-węzła muszą widzieć te same bajty. Zachować reguły `memfd`, SysV SHM oraz własność buforów DRM. Sama flaga `VMM_FLAG_BORROWED` opisuje właściciela ramki, nie zasady dziedziczenia.
- [ ] Obsłużyć podział zakresu przy `mprotect`, częściowym `munmap` i `MAP_FIXED`, zwalnianie przy `exec` i wyjściu, błędy alokacji oraz unieważnianie TLB na CPU używających danej przestrzeni. Rezerwować pamięć dla nowych wpisów przed zmianą istniejących mapowań.

**Odbiór.** Dodać do [compattest](../userland/bin/compattest.c#L702) trzy próby. Po zmianie `A` na `B` w mapowaniu TmpFS drugie mapowanie i `pread` widzą `B`. Po zapisie dziecka rodzic widzi `B` dla anonimowego `MAP_SHARED` i `A` dla `MAP_PRIVATE`. Powtórzyć po zamknięciu fd, przy częściowym odmapowaniu i na 4 CPU. Zachować testy `memfd` i `shmtest`.

### M2. Mapowanie plików dyskowych i `msync`

Po M1 i D4 powiązać strony danych z parą `(i-węzeł, indeks strony)`. Jedna kopia danych obsługuje zwykłe I/O i `mmap`. Zachować `bcache` dla metadanych i zadbać o spójność przy zwalnianiu i ponownym przydziale bloków. Strony zapisane przez mapowanie oznaczać jako zmienione. Dodać `msync(2)` pod numerem 26, przekazywanie błędów do `fsync` oraz unieważnianie stron po skróceniu pliku. Odczyt z dysku w obsłudze błędu strony musi odbywać się poza blokadą tablic stron, z ponowną weryfikacją zakresu po wybudzeniu.

**Odbiór.** Zmienić plik przez mapowanie współdzielone, sprawdzić wynik przez `pread`, wykonać `msync(MS_SYNC)` i ponowny start. Zmiany prywatne nie mogą trafić do pliku. Sprawdzić `truncate`, końcówkę niepełnej strony i `SIGBUS` przy dostępie do pełnej strony za końcem pliku.

## P2 — nowe możliwości sprzętowe i wydajność

### H1–H4. Nośniki danych

Każdy sterownik korzysta z D1–D2. Test trwałości z D5 uruchamia się na tym samym zestawie plików dla każdego typu dysku.

| Zadanie | Zakres pierwszej implementacji | Test odbiorczy |
|---|---|---|
| H1. GPT i MBR | Widok partycji z przesunięciem i długością w sektorach urządzenia nadrzędnego. Cztery wpisy podstawowe MBR, ochronny MBR, CRC nagłówków i tablic GPT, odczyt kopii zapasowej. Zachować obsługę Ext2 na całym dysku | Dwie partycje o różnej wielkości. Zapis na pierwszej pozostawia drugą bez zmian. Sprawdzić poprawną kopię zapasową GPT i dysk bez tablicy |
| H2. VirtIO Block | Wykorzystać [PCI](../kernel/include/drivers/pci.h#L67) i doświadczenia z VirtIO-Net. Jedna kolejka, odczyt, zapis, flush, urządzenia tylko do odczytu, obsługa zakończeń i pełnej kolejki | QEMU `virtio-blk-pci`, `/dev/vda`, zapis z kilku wątków i ponowny start |
| H3. NVMe | Kolejka administracyjna, wykrycie przestrzeni nazw, jedna para kolejek I/O, DMA, odczyt, zapis, flush i przywrócenie działania po przekroczeniu czasu | QEMU `nvme`, sprawdzenie rozmiaru bloku i zapisu przekraczającego granicę strony, potem próba na sprzęcie |
| H4. USB Mass Storage | Rozszerzyć [usb_hcd_ops_t](../kernel/include/drivers/usb.h#L236) o transfery bulk, najpierw w xHCI. Dodać transport BOT, podstawowe polecenia SCSI i obsługę odłączania w [wątku USB](../kernel/src/drivers/usb/usb.c#L462) | Podłączyć i odłączyć `usb-storage` za koncentratorem. Oczekujące I/O kończy się błędem po odłączeniu. Ponowne podłączenie nie korzysta ze starych buforów |

### S1–S2. Timery i planista SMP

- **S1. Kolejka terminów.** Zastąpić przeglądanie [wszystkich śpiących wątków](../kernel/src/sched/sched.c#L286) i [wszystkich timerfd](../kernel/src/fs/timerfd.c#L55) kolejką uporządkowaną według terminu. Zacząć od kopca minimum z możliwością anulowania. Zachować rozróżnienie `CLOCK_MONOTONIC` i `CLOCK_REALTIME`. Przy 1000 odległych terminach obsługa pojedynczego tyknięcia powinna sprawdzić wyłącznie najbliższy termin, a spóźniony timer okresowy zwrócić pełną liczbę wygaśnięć.
- **S2. Statystyki i przypisanie CPU.** Najpierw dodać rzeczywiste liczniki czasu, przełączeń i obciążenia na CPU do [ProcFS](../kernel/src/fs/procfs.c#L190). Następnie wprowadzić `sched_setaffinity(2)` pod numerem 203, maski wątków i zgodne `sched_getaffinity`. Po pomiarze czasu oczekiwania na `g_sched_lock` rozważyć kolejki per CPU i przenoszenie pracy między nimi. Porównać 1, 4 i 8 CPU przy tym samym obciążeniu. Sprawdzić maski po `fork`, migracji i wybudzeniu oraz zgodność z `rseq`.

### N1–N2. Konfiguracja interfejsów i TCP

- **N1. Konfiguracja IPv4.** Udostępnić stan z [rejestru netif](../kernel/src/net/netif.c#L28) przez `ioctl` gniazd. Dodać enumerację, indeksy, flagi, adres, maskę, MTU i trasy z wyborem najdłuższego prefiksu. Podłączyć [getifaddrs](../libc/src/net/if.c#L46) i [ifconfig](../userland/bin/ifconfig.c#L61). Przenieść adresy QEMU ze sterowników do profilu startowego. Klient DHCP i ustawianie DNS należą do przestrzeni użytkownika. Testować bez karty, z E1000 i VirtIO-Net jednocześnie oraz w podsieci innej niż `10.0.2.0/24`.
- **N2. Niezawodność TCP.** Po E1 i S1 dodać kolejkę niepotwierdzonych danych, ponawianie transmisji z limitem czasu, okno odbiorcy, kontrolę przeciążenia i składanie segmentów poza kolejnością w [tcp.c](../kernel/src/net/tcp.c#L178). Testować na lokalnym łączu dwóch maszyn QEMU z utratą, duplikacją i zmianą kolejności pakietów. Porównać sumy kontrolne pliku po obu stronach, zachowanie `poll` przy pełnym buforze i zakończenie po rozłączeniu.

## Wzorce z Linuksa 6.12

Odnośniki prowadzą do wersji `v6.12` w rewizji `adc218676eef`. Wzorce dotyczą podziału odpowiedzialności między sterownik, system plików i jądro. SzpontOS może je zastosować w swoich strukturach VFS, PMM i kolejkach oczekujących.

| Obszar | Co warto wykorzystać |
|---|---|
| Dysk i bufory | [Wybór pojemności ATA](https://github.com/torvalds/linux/blob/v6.12/drivers/ata/libata-core.c#L1122) i [wynik synchronicznego zapisu bufora](https://github.com/torvalds/linux/blob/v6.12/fs/buffer.c#L2846) |
| VFS i Ext2 | [Wspólna obsługa statystyk](https://github.com/torvalds/linux/blob/v6.12/fs/statfs.c#L86), [sprawdzanie grup](https://github.com/torvalds/linux/blob/v6.12/fs/ext2/super.c#L681), [przydział bloków](https://github.com/torvalds/linux/blob/v6.12/fs/ext2/inode.c#L624), [zastąpienie pliku](https://github.com/torvalds/linux/blob/v6.12/fs/ext2/namei.c#L317) i [fsync](https://github.com/torvalds/linux/blob/v6.12/fs/ext2/file.c#L153) |
| Zdarzenia i terminale | [Zgłoszenie gotowości](https://github.com/torvalds/linux/blob/v6.12/fs/eventpoll.c#L1308), [różnica między LT i ET przy doręczeniu](https://github.com/torvalds/linux/blob/v6.12/fs/eventpoll.c#L1885) i [stan pojedynczego TTY](https://github.com/torvalds/linux/blob/v6.12/drivers/tty/tty_io.c#L1393) |
| Pamięć | [Obiekt dla anonimowego mapowania współdzielonego](https://github.com/torvalds/linux/blob/v6.12/mm/shmem.c#L5289) i [obsługa zapisu strony współdzielonej](https://github.com/torvalds/linux/blob/v6.12/mm/memory.c#L5351) |
| Sterowniki | [Weryfikacja GPT](https://github.com/torvalds/linux/blob/v6.12/block/partitions/efi.c#L581), [zakończenia VirtIO Block](https://github.com/torvalds/linux/blob/v6.12/drivers/block/virtio_blk.c#L351), [kolejki NVMe](https://github.com/torvalds/linux/blob/v6.12/drivers/nvme/host/pci.c#L2305) i [transport USB BOT](https://github.com/torvalds/linux/blob/v6.12/drivers/usb/storage/transport.c#L1115) |
| Czas i sieć | [Obsługa terminów](https://github.com/torvalds/linux/blob/v6.12/kernel/time/hrtimer.c#L1723), [średnie obciążenie](https://github.com/torvalds/linux/blob/v6.12/kernel/sched/loadavg.c#L349), [konfiguracja interfejsu](https://github.com/torvalds/linux/blob/v6.12/net/core/dev_ioctl.c#L511), [kolejność danych TCP](https://github.com/torvalds/linux/blob/v6.12/net/ipv4/tcp_input.c#L5223) i [retransmisje](https://github.com/torvalds/linux/blob/v6.12/net/ipv4/tcp_timer.c#L520) |

## Integracja zmian

Nowe wywołania systemowe wymagają spójnej numeracji w [jądrze](../kernel/include/syscall/syscall.h) i [libc](../libc/include/sys/syscall.h), deklaracji, obsługi w dyspozytorze i testu z przestrzeni użytkownika. Struktury i stałe urządzeń trafiają do `kernel/include/uapi/`. Nowe pliki C należy dopisać do odpowiednich Makefile i odświeżyć bazę przez `make compile-commands`.

Przy zmianach pamięci stosować `PHYS_ADDR_MASK`, `PHYS_TO_VIRT()` i sprawdzane kopie `usercopy`. Testy SMP muszą uwzględniać unieważnianie TLB i wycofanie nieudanych operacji. Dane planisty dla poszczególnych CPU można trzymać w osobnej tablicy indeksowanej `cpu_id`, zachowując układ `cpu_t` wymagany przez asembler.
