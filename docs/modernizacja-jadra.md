# Modernizacja jądra SzpontOS

**Pierwszy cel to Szpont Experience uruchamiany z dysku bez ISO, z trwałymi danymi w `/etc`, `/usr` i `/home` oraz akceleracją OpenGL przez Virgl.** Punktem odniesienia jest QEMU na `q35` z UEFI, dyskiem SATA AHCI i VirtIO-GPU. Pierwszą proponowaną platformą do testów na fizycznym komputerze jest Intel Gen9.

Prace można zacząć równolegle od **G1** (negocjacja VirtIO), **D1** (partycje GPT) i **K1** (zdarzenia). Każde zadanie ma własny test odbiorczy. Numery wydań są propozycją kolejności integracji.

## Stan prac — 22 grudnia 2026

- **G1:** sterownik wybiera obsługiwane funkcje, wymaga `VERSION_1`, sprawdza `FEATURES_OK` i pozostaje przy kolejce `split`. Testy QMP dla `packed=off/on` potwierdziły brak `RING_PACKED` po stronie gościa, odpowiedź na zapytanie o ekran i niejednolity obraz 1920 × 1080. Próba Virgl 3D nadal wymaga hosta z rendererem.
- **G2 — kolejka `split`, DMA i transport PCI:** wspólna pula obsługuje deskryptory bezpośrednie i opcjonalne `INDIRECT_DESC`, a test hostowy wykonuje trzy serie po 70 000 żądań, w tym próby współbieżne. Transport modern PCI weryfikuje capabilities i zakresy BAR, negocjuje funkcje i konfiguruje kolejki. Wspólny alokator DMA obsługuje nieciągłe strony i limity adresowania 32/64-bitowego; GPU używa go dla dodatkowych danych poleceń. MSI-X działa na 1 i 4 CPU. Osobny wątek prezentacji 2D oczekuje bez spinlocków, a producenci obrazu zapisują bufor pośredni. Virgl nadal korzysta z synchronicznego odpytywania; nie jest to ukończenie całego G2.
- **D1:** dodano widoki partycji, GPT z kontrolą CRC i kopią zapasową, cztery wpisy podstawowe MBR, atrybut tylko do odczytu oraz `PARTUUID` w SysFS. `mount` rozpoznaje `PARTUUID=` i `UUID=` i odrzuca niejednoznaczne identyfikatory. Zajęcie zakresu przy montowaniu czeka na wcześniejszy surowy zapis, a zapis przez cały dysk respektuje zamontowane partycje.
- **Walidacja D1:** `make check-partitions` obejmuje granice partycji, sumę SHA256 sąsiedniego woluminu, uszkodzone nagłówki i tablice GPT, nakładające się zakresy, zmianę kolejności dysków i konflikt identyfikatorów. Przypadek montowania podczas trwającego zapisu ma test z kontrolowanym opóźnieniem. QEMU AHCI w wersji 10.0.2 dopuszcza wyłącznie sektory logiczne 512 B; wariant 4096 B sprawdza produkcyjny kod warstwy blokowej, parsera partycji i kolejek oczekujących w teście hostowym. Sprzętowa ścieżka AHCI 4Kn pozostaje do sprawdzenia na odpowiednim urządzeniu lub emulatorze.
- **D2:** [generator obrazu systemowego](../scripts/make_system_disk.py) tworzy GPT z ESP FAT32, systemowym Ext2 i opcjonalnym osobnym `/home`. Kopiuje metadane według tych samych reguł co initramfs, zachowuje dowiązania, sprawdza zależności ELF i limity Ext2. Publikuje obraz dopiero po kontroli GPT, FAT i Ext2; istniejącego pliku nie zastępuje. ESP zawiera także mały initramfs ratunkowy.
- **D3:** PID 1 wybiera partycję z `root=PARTUUID=`, przenosi montowania systemowe i przełącza `/` na Ext2 bez zmiany PID. Nieudane ładowanie programu lub biblioteki przywraca korzeń ratunkowy. Przy wyłączeniu `init` odmontowuje woluminy podrzędne i przełącza `/` w tryb tylko do odczytu; błąd synchronizacji zatrzymuje wyłączanie i udostępnia tryb konserwacji. Próby obejmują trwałość `/etc`, `/usr`, `/home` oraz zmianę kolejności dysków. Pełny pulpit z dysku i instalator D4 wymagają osobnych prób.
- **Stabilizacja SMP:** odtworzono wyścig `process_exit`–`waitpid` przy rozruchu na 4 CPU. Dodano stan `PROCESS_EXITING`, a publikację zombie i powiadomienie rodzica przeniesiono za sprzątanie zasobów. `wait4` kopiuje status przez `copy_to_user`. Test `processcheck` oraz cel `make check-processes` sprawdzają kończenie procesów i powtarzane rozruchy.
- **Czas życia TmpFS:** rozszerzenie testu procesów ujawniło zwalnianie otwartego węzła w `unlink`. TmpFS korzysta teraz z referencji wpisów katalogowych, wyszukiwań VFS i otwartych opisów plików. Usunięty plik żyje do ostatniego zamknięcia, także przez `dup` i `fork`. Nie oznacza to ukończenia K2: współdzielenie stron i VMA nadal pozostają do wdrożenia.
- **K1 — pierwszy podetap:** VFS ma metodę `poll` dla obiektu otwartego pliku. `eventfd`, `timerfd` i `signalfd` zgłaszają przez nią gotowość i budzą oczekiwanie VFS po zmianie stanu; `poll`, `select` i `epoll` nie muszą już okresowo odpytywać tych urządzeń. Testy obejmują 80 deskryptorów i oczekiwania bez limitu czasu. Kolejka zdarzeń ET, własność rejestracji po `dup`/`close` i migracja pozostałych sterowników nadal są do zrobienia.

## Punkt wyjścia

Analiza kodu dotyczy rewizji `8346458`. Próby wykonano w QEMU 10.0.2 na wcześniej zbudowanym `build/cli/szpontos.iso`. Wyniki dotyczą tego obrazu. [Poprzedni plan](plan-jadra.md) opisuje prace nad trwałym `/home` od rewizji `e4a5046`.

| Obszar | Co udało się potwierdzić | Następny krok |
|---|---|---|
| Trwały `/home` | Zapisane logi testów ATA i AHCI zawierają `HOMECHECK_PASS` po ponownym starcie. [Test dysków](../scripts/test_kernel.py#L134) sprawdza też zawartość przez `debugfs` i spójność przez `e2fsck`. | Rozszerzyć test na cały system i partycje. |
| Rozruch UEFI | OVMF i Limine załadowały jądro z wirtualnego FAT na VirtIO Block i NVMe bez ISO. W obu przypadkach [jądro montuje initramfs](../kernel/src/main.c#L180) jako `/`. | Uruchomić `/bin/init` i biblioteki z Ext2. |
| Kontrolery dysków | Przy jednoczesnym podłączeniu SATA, NVMe i VirtIO Block wszystkie były widoczne na PCI. W `/sys/class/block` pojawiło się tylko `sda`. | Użyć AHCI do pierwszej instalacji, potem dodać sterowniki VirtIO Block i NVMe. |
| USB | Start z USB w OVMF 4M kończył się wyjątkiem `#GP` przed pierwszym komunikatem jądra. Obraz z USB CD startował przez SeaBIOS. | Osobno sprawdzić rozruch UEFI i dostęp do nośnika po przejęciu kontrolera przez jądro. |
| VirtIO-GPU | Przy `packed=off` działa 2D. Przy `packed=on` QMP potwierdziło przyjęcie `VIRTIO_F_RING_PACKED`, po czym `GET_DISPLAY_INFO` (`0x100`) przekroczyło limit czasu. | Uzgadniać wyłącznie obsługiwane funkcje. |
| Virgl i pulpit | QEMU nie miało dostępu do urządzenia renderującego hosta. Dotychczasowe logi pulpitu potwierdzają uruchomienie z ShadowFB. | Zweryfikować 3D na hoście z dostępnym GPU, a następnie akcelerację Xorga i SzpontUI. |
| Zdarzenia i pamięć | Na 4 CPU `epolltest` ponownie zwrócił to samo zdarzenie `EPOLLET`. `sharedcheck` zwrócił `File=1 private=0 shared=1`. | Naprawić obie ścieżki i usunąć odpowiadające im wyjątki `XFAIL`. |

## Proponowane wydania

| Wersja | Zakres | Kryterium odbioru |
|---|---|---|
| 0.2 | G1–G2, K1–K2. VirtIO, DMA, zdarzenia i pamięć współdzielona | VirtIO-GPU działa przy obu ustawieniach `packed`. `epolltest` i `sharedcheck` przechodzą na 1 i 4 CPU. |
| 0.3 | D1–D4. GPT, rozruch z Ext2 i instalator UEFI | Instalacja na pustym dysku AHCI uruchamia się dwukrotnie po odłączeniu ISO. |
| 0.4 | G3–G6. DRM, Virgl, prezentacja klatek i Glamor | Dwie aplikacje 3D działają równocześnie, pulpit wyświetla poprawne klatki, a zamknięcie sesji zwalnia zasoby. |
| 0.5 | H1–H4. VirtIO Block, NVMe, USB Mass Storage i audio | Ten sam test trwałości przechodzi na nowych dyskach. System odtwarza strumień PCM. |
| 0.6 | K3–K4. Pamięć podręczna stron, ładowanie na żądanie i SMP | Współdzielone mapowania Ext2 są spójne z I/O. Dostępne są pomiary czasu CPU i opóźnień wybudzania. |
| 0.7 | G7. Natywna grafika Intel | Wybrany model Gen9 przechodzi test renderowania przez Iris i wielokrotny restart sesji. |
| 0.8 | G8. Vulkan przez Venus i eksperymentalna sesja Wayland | Test Vulkan odczytuje poprawny obraz. Kompozytor Wayland wyświetla klatki dwóch klientów. |
| 0.9–1.0 | Sprzęt przenośny, sieć, aktualizacje i odzyskiwanie | Na sprzęcie referencyjnym przechodzą instalacja, aktualizacja, powrót do poprzedniej wersji i wznowienie pracy. |

## G. Akceleracja grafiki

### G1. Poprawna negocjacja funkcji VirtIO

[Sterownik GPU](../kernel/src/drivers/virtio_gpu.c) w punkcie wyjścia przepisywał obie maski funkcji urządzenia do konfiguracji gościa, tworząc kolejkę z oddzielnymi tablicami `desc`, `avail` i `used`. Po uzgodnieniu układu `packed` urządzenie interpretowało te dane w innym formacie.

- [x] Wyznaczać przecięcie funkcji urządzenia i sterownika. Dla transportu modern wymagać `VIRTIO_F_VERSION_1`. Pozostać przy kolejce `split`, również gdy host oferuje `packed`.
- [x] Odczytać ponownie `FEATURES_OK` przed konfiguracją kolejek. Przy odmowie wycofać inicjalizację i zachować konsolę Limine. Udostępnić 3D po udanym sprawdzeniu zestawu możliwości Virgl i utworzeniu kontekstu.
- [x] Dodać do testów QEMU oba ustawienia `packed`. Zapisać wynegocjowane funkcje i wynik pierwszej komendy w logu.

**Odbiór.** W obu próbach w polu `guest-features` odpowiedzi QMP `x-query-virtio-status` brakuje `VIRTIO_F_RING_PACKED`. Sterownik otrzymuje poprawną odpowiedź na `GET_DISPLAY_INFO` i wyświetla obraz przez VirtIO-GPU. Samo dotarcie do powłoki może oznaczać powrót do framebuffera Limine.

### G2. Wspólne kolejki, DMA i przerwania

Po G1 wydzielono z [VirtIO-GPU](../kernel/src/drivers/virtio_gpu.c) transport PCI i obsługę kolejek `split`. Drugim użytkownikiem będzie VirtIO Block. [VirtIO-Net](../kernel/src/drivers/virtio_net.c#L54) korzysta obecnie z portów I/O, więc jego migracja wymaga osobnej próby sieciowej.

- [x] Dodać pulę deskryptorów, identyfikatory żądań, bariery pamięci, obsługę pełnej kolejki i zwracanie deskryptorów po zakończeniu pracy urządzenia.
- [x] Współdzielić alokację DMA z uwzględnieniem szerokości adresów urządzenia. Obsłużyć listy rozproszonych stron (scatter-gather), aby duże bufory nie wymagały ciągłego obszaru RAM.
- [ ] Rozszerzyć [PCI](../kernel/src/drivers/pci.c#L237) o przydział wektorów MSI-X. Po starcie planisty usypiać oczekujące wątki i budzić je po przerwaniu. Przy wczesnym starcie ograniczyć czas odpytywania, jak w [AHCI](../kernel/src/drivers/ahci.c#L288).

**Odbiór.** Przetworzyć ponad 65 536 żądań, zapełnić kolejkę i wymusić opóźnienie odpowiedzi. Każde żądanie kończy się raz. Po przekroczeniu limitu czasu sterownik odzyskuje pamięć DMA dopiero po zatrzymaniu dostępu urządzenia do buforów. Wątek nie śpi pod spinlockiem.

**Zrealizowany podetap — wspólna kolejka.** [virtqueue.c](../kernel/src/drivers/virtqueue.c) obsługuje kolejki o potęgowej wielkości od 1 do 32 768 deskryptorów. `submit` publikuje cały łańcuch i zwraca `EAGAIN` bez zmiany stanu przy braku miejsca. `pop` rozpoznaje zakończenie po identyfikatorze głowy, dopuszcza inną kolejność odpowiedzi i zwraca łańcuch do puli w czasie stałym. Metadane i referencje żądań pozostają poza pamięcią zapisywalną przez urządzenie. Błędny identyfikator, długość odpowiedzi lub postęp indeksu blokują kolejkę bez zwalniania nadal używanych buforów. Po rozszerzeniu o scatter-gather obsługuje także opcjonalne `INDIRECT_DESC`; nadal nie negocjuje `EVENT_IDX` ani `PACKED`.

GPU nie zakłada już stałych numerów deskryptorów 0–3; sprawdza oba zakończenia i odpowiedzi pary transfer–flush. Timeout blokuje dalsze wysyłanie i wymusza reset zamiast ponownego użycia buforów polecenia. Podczas nieudanej inicjalizacji strony DMA są zwalniane tylko po potwierdzonym resecie. Błąd w czasie pracy wyłącza GPU i zachowuje strony; automatyczne odtworzenie kontekstów po resecie nie jest jeszcze dostępne. GPU korzysta teraz ze wspólnego `dma_alloc_zero`; listy buforów kolejki nie zastępują przyszłego alokatora nieciągłych stron.

[Regresja hostowa](../scripts/tests/virtqueue_regression.c) należy do `make check-host` i sprawdza geometrię, granice adresów DMA, scatter-gather, pełną kolejkę bez częściowej publikacji, krótkie i uszkodzone odpowiedzi, zakończenia poza kolejnością, spóźnioną odpowiedź po zablokowaniu kolejki, zawinięcie indeksów 16-bitowych oraz współbieżne wysyłanie z czterech wątków. Ten test produkcyjnego kodu nie zastępuje próby 70 000 rzeczywistych poleceń GPU. QEMU dla `packed=off/on` potwierdza użycie wspólnej kolejki, negocjację wyłącznie `VERSION_1` i obraz 1920 × 1080. Dotychczasowe synchroniczne oczekiwanie GPU pozostaje do zastąpienia przerwaniami; przed dodaniem snu trzeba także usunąć oczekiwanie na GPU spod blokad wywołujących go ścieżek DRM i konsoli.

**Wynik podetapu, 22 grudnia 2026.** Drzewo robocze na bazie `8346458`, profil CLI, QEMU 10.0.2, domyślny rozruch BIOS. `make check-host` i pełne `make check-kernel` zakończyły się kodem 0 (narzędzia e2fsprogs i util-linux muszą być w `PATH`). Przeszły próby GPU VirtIO 2D na `q35`, 4 CPU, `packed=off/on`, scenariusze live i trwałości Ext2 na ATA/1 CPU oraz AHCI/4 CPU, ponawianie zapisu, powrót do ulotnego `/home` i zestaw partycji GPT/MBR. Logi COM1 są w `build/cli/*-gpu-packed-*.log`, `build/cli/*cpu-*.log` i `build/cli/partitions-*.log`. Dwa znane przypadki `epolltest` i `sharedcheck` nadal mają status `XFAIL`. Osobne 10 uruchomień najnowszej regresji kolejki pod ASan/UBSan przetworzyło 1 400 000 żądań w próbach współbieżnych bez błędów, oprócz przypadków geometrii i błędów. Próby geometrii obejmują dwukrotne zajęcie i zwolnienie całej puli dla każdej wielkości kolejki od 1 do 32 768. W tym podetapie nie powtarzano prób UEFI ani Virgl 3D.

**Kolejny podetap — transport modern PCI.** [virtio_pci.c](../kernel/src/drivers/virtio_pci.c) udostępnia wykrywanie rejestrów, reset, negocjację, konfigurację kolejki i powiadomienia. Parser ma limit przejść, wykrywa cykle oraz nachodzące nagłówki capabilities. Sprawdza długości, wyrównanie i granice regionów MMIO, odrzuca BAR-y portowe oraz drugą połowę BAR-u 64-bitowego i wymaga common/notify/ISR. Konfiguracja urządzenia jest opcjonalna. Gdy urządzenie publikuje kilka alternatywnych capabilities danego typu, wybierana jest pierwsza. Uzgadniane są tylko zaimplementowane funkcje; `VERSION_1` jest wymagane, a rozszerzenia transportu pozostają wyłączone. Obliczanie adresu notify używa mnożenia 64-bitowego i sprawdza całą szerokość zapisu. Odczyty konfiguracji używają dostępu właściwej szerokości oraz ograniczonych powtórzeń przy zmianie `config_generation`.

PCI ma teraz blokadę całej transakcji CF8/CFC, wspólną dla CPU i obsługi przerwań. Nowa ścieżka mapowania ogranicza się do wskazanego zakresu BAR i sprawdza wynik `vmm_map_page`. Pomiar wcześniej niezbadanego BAR-u wymaga urządzenia nieprowadzącego operacji; przy wyłączonym dekodowaniu adresów zapamiętuje i odtwarza oba słowa BAR-u oraz rejestr poleceń. Dotyczy to także GPU, którego apertury nie są mierzone przez enumerator przy aktywnym ekranie startowym. Rejestry są mapowane jako niebuforowane i niewykonywalne. Po błędzie nie publikuje się częściowo zainicjalizowanego transportu. Utworzone mapowania MMIO pozostają globalne w jądrze; nie są to przydzielone bufory DMA. Zamykanie transportu odtwarza rejestr poleceń PCI; przy nieudanym resecie wyłącza bus mastering, ale nie zezwala na odzyskanie stron DMA.

[Test transportu](../scripts/tests/virtio_pci_regression.c) uruchamia produkcyjny kod PCI, kolejki i transportu na modelu przestrzeni konfiguracji i rejestrów MMIO. Sprawdza BAR-y 32/64-bitowe, poprawne i błędne capabilities, przepełnienia i niekanoniczne adresy, brak wymaganych funkcji i odmowę `FEATURES_OK`, dwie kolejki z różnymi limitami, adresy DMA powyżej 4 GiB, położenie notify, szerokości dostępu do konfiguracji i zmianę generacji, błędy mapowania, odmowę włączenia kolejki oraz timeout resetu. Cztery wątki wykonują po 10 000 iteracji dostępu CF8/CFC z wymuszonym przeplotem. Test należy do `make check-host`; 10 uruchomień pod ASan/UBSan zakończyło się poprawnie. Test QEMU wymaga teraz także potwierdzenia użycia wspólnego transportu w logu GPU. MSI-X, usypianie oczekujących wątków i migracja VirtIO-Net pozostają poza tym podetapem.

**Walidacja po wydzieleniu transportu, 22 grudnia 2026.** Na tej samej bazie `8346458`, w profilu CLI i QEMU 10.0.2, ponowne pełne `make check-kernel` zwróciło 0: GPU `packed=off/on`, ATA/1 CPU, AHCI/4 CPU, trwałość `/home`, błędy zapisu i partycje. `epolltest` i `sharedcheck` nadal są `XFAIL`. Regresja PCI przeszła także przy `-O2`; 10 prób ASan/UBSan objęło łącznie 400 000 iteracji współbieżnego dostępu do konfiguracji, obok przypadków błędów i inicjalizacji. Próba `test_uefi.py` zatrzymała się przed zbudowaniem obrazu i uruchomieniem OVMF: na hoście brakowało `mcopy` z mtools. Wcześniejszego wyniku D3 nie należy traktować jako ponownej walidacji UEFI dla tego podetapu. Virgl 3D nie sprawdzano.

**Podetap — scatter-gather i deskryptory pośrednie.** [dma.c](../kernel/src/drivers/dma.c) przydziela osobne, wyzerowane strony, z pełnym wycofaniem po błędzie PMM lub alokacji metadanych. Dla urządzenia 32-bitowego nie korzysta z RAM powyżej 4 GiB. Udostępnia kopiowanie przez granice stron oraz budowanie list segmentów dla wybranego zakresu, z opcjonalnym scalaniem fizycznie sąsiadujących stron. Za mała tablica wynikowa pozostaje niezmieniona. [Test DMA](../scripts/tests/dma_regression.c) wykorzystuje produkcyjny PMM z referencjami, RAM poniżej i powyżej 4 GiB, fragmentację oraz rzeczywiste wyczerpanie ramek.

VirtIO-GPU przechowuje dodatkowe dane komend w takim buforze zamiast w ciągłym obszarze 512 KiB. Lista pamięci obrazu dla `RESOURCE_ATTACH_BACKING` przechodzi przez wiele stron DMA; gdy host oferuje `INDIRECT_DESC`, jej deskryptory trafiają do oddzielnej tabeli. Tablica pozostaje przypięta do zakończenia komendy, a długość łańcucha nadal respektuje limit kolejki. Brak tej funkcji zachowuje ścieżkę bezpośrednią. Sam obraz scanout oraz bufory zasobów DRM nadal wymagają fizycznie ciągłej pamięci — ich migracja nie należy do tego podetapu.

**Podetap — MSI-X, bez usypiania GPU.** [PCI](../kernel/src/drivers/pci.c) weryfikuje pełny łańcuch capabilities, zakresy tabeli i PBA, konflikty z MSI oraz nachodzenie na rejestry VirtIO. Konfiguruje wpis 0, maskuje pozostałe wpisy, sprawdza odczytem zapisane adresy i sterowanie oraz odtwarza własne bity polecenia PCI przy wyłączeniu lub błędzie. Pula `0x60–0x7f` pozwala obsłużyć 32 funkcje PCI. Wektor pozostaje zarezerwowany dla danej funkcji przez czas życia jądra, również po wyłączeniu; spóźnione przerwanie nie trafi do innego urządzenia. Wyłączenie odłącza callback i czeka na koniec trwającego handlera, także przy odmowie wyłączenia przez sprzęt. Samo wyłączenie przerwań nie uprawnia do zwolnienia DMA.

Transport wiąże wskazaną, skonfigurowaną kolejkę i zmiany konfiguracji ze wspólnym wpisem MSI-X. Przy odmowie przydziału wektora VirtIO wycofuje powiązanie; odpytywanie jest dozwolone tylko po potwierdzeniu bezpiecznego wycofania. Reset i zamknięcie najpierw odłączają handler. GPU odczytuje ISR przed EOI i zlicza odebrane przerwania bez przejmowania blokad GPU, DRM lub konsoli. `/sys/class/drm/card0/irq_vector` pokazuje wektor albo ujemny błąd przy odpytywaniu, a `irq_count` liczbę odebranych przerwań. Nadal trzeba zastąpić aktywne oczekiwanie i usunąć je spod blokad wywołujących ścieżek DRM i konsoli; ostatni punkt G2 pozostaje otwarty.

Test hostowy PCI obejmuje tabelę 2048 wpisów, niepoprawne capabilities i BAR-y, odrzucone zapisy MMIO i włączenie MSI-X, wyczerpanie puli wektorów, ponowienie po błędzie, spóźnione przerwanie i wyłączenie podczas trwającego callbacku. Test QEMU wykonuje 12 prób: `packed=off/on` × `indirect_desc=off/on`, z MSI-X na 1 i 4 CPU oraz z `vectors=0` na 4 CPU. Wymaga poprawnego obrazu, negocjacji funkcji oraz dodatniego licznika przerwań dla MSI-X; w trybie odpytywania licznik ma pozostać zerowy. Logi COM1 i argumenty QEMU są w `build/cli/q35-*gpu-packed-*-vectors-*.log` i odpowiadających im plikach `.json`.

Przeniesienie próby GPU aż do uruchomienia powłoki ujawniło sporadyczne zakleszczenie istniejącej blokady transakcji. Zrzut QMP na 1 CPU pokazał zapis konsoli w `virtio_gpu_flush`, oczekujący na zajętą `g_virtio_gpu_lock`, przy wolnych blokadach MSI-X i oczekującym timerze LAPIC. Właściciel blokady mógł zostać wywłaszczony przez timer, po czym kolejny wątek konsoli zajmował CPU w aktywnym oczekiwaniu. Synchroniczna ścieżka używa teraz `irqsave` i odtwarza poprzedni stan przerwań po całej transakcji, również na ścieżkach błędów. Nie jest to rozwiązanie docelowego oczekiwania: podczas odpytywania opóźnia także timer i obsługę MSI-X. Przed poprawką dodatkowa seria zatrzymała się na pierwszym starcie; po poprawce przeszło 30 kolejnych startów na 1 CPU z `packed=on`, `indirect_desc=off` i `vectors=3`. Zrzut sprzed poprawki zachowano w `build/cli/gpu-msix-lock-before.snapshot`.

**Wynik podetapu MSI-X, 22 grudnia 2026.** Drzewo robocze na bazie `8346458`, profil CLI, QEMU 10.0.2 (`pve-qemu-kvm_10.0.2-4`), BIOS SeaBIOS/Limine. Po poprawce blokady pełne `make check-kernel` zwróciło 0: 12 prób GPU na `q35`, żywy system bez dysku, trwałość i ponawianie zapisu Ext2 na ATA/1 CPU oraz AHCI/4 CPU, a także partycje GPT/MBR i niepoprawne identyfikatory. GPU we wszystkich próbach wyświetlało niejednolity obraz 1920 × 1080. Przy MSI-X odczytano wektor 96 i dodatni licznik, przy `vectors=0` wynik `-19` i licznik 0. `epolltest` i `sharedcheck` nadal są `XFAIL`. `make check-host` przeszedł również po rozszerzeniu przypadków błędów resetu i odmowy wyłączenia MSI-X. Dziesięć uruchomień najnowszego testu PCI pod ASan/UBSan i osobna seria 10 prób `-O2` zakończyły się poprawnie. UEFI, Virgl 3D i 70 000 rzeczywistych poleceń GPU nie były w tym podetapie testowane.

**Podetap — usypianie wątku prezentacji 2D.** Przed startem planisty GPU przekazuje kolejkę jednemu wątkowi jądra. Konsola i ścieżki 2D DRM kopiują zmiany do bufora pośredniego przez [scanout.c](../kernel/src/drivers/scanout.c), łącząc prostokąty zmian. Producent nie wysyła komend ani nie czeka na GPU pod blokadą DRM lub konsoli. Wątek prezentacji kopiuje zgłoszony obszar do obrazu DMA i nie zmienia go do poprawnego zakończenia obu poleceń `TRANSFER_TO_HOST_2D` i `RESOURCE_FLUSH`. Obie odpowiedzi muszą zawierać właściwy `fence_id` oraz flagę `FENCE`; sam wpis `used` nie wystarcza. Zapisy napływające podczas prezentacji pozostają do następnej klatki. Czyszczenie konsoli również zgłasza zmieniony obszar.

[virtqueue_wait.c](../kernel/src/drivers/virtqueue_wait.c) rejestruje oczekiwanie przed ponownym sprawdzeniem kolejki. MSI-X wybudza oczekującego po odczycie ISR; bez wektora wątek usypia między odczytami. Ograniczone czasowo sprawdzenia tolerują utratę przerwania. Wczesny rozruch zachowuje odpytywanie z limitem jednej sekundy. Oczekiwanie blokujące odrzuca wyłączone przerwania, a po rejestracji ponownie oblicza pozostały czas, uwzględniając wywłaszczenie. Żaden sen nie odbywa się pod blokadą kolejki, GPU ani bufora obrazu. Przy błędnej odpowiedzi lub przekroczeniu czasu GPU jest wyłączane i resetowane; bufory pozostają przypięte także przy odmowie resetu. Ten podetap celowo nie przywraca urządzenia ani kontekstów po awarii.

[Regresja prezentacji](../scripts/tests/present_regression.c) wykonuje produkcyjny kod bufora pośredniego, kolejki, oczekiwania, kolejek oczekujących i transakcji wątku GPU. Czterech producentów zapisuje obraz podczas opóźnionej prezentacji. Test obejmuje wybudzenie pomiędzy rejestracją a snem, utracone przerwanie, brak MSI-X, limit czasu po wywłaszczeniu i odmowę snu przy wyłączonych przerwaniach. Model urządzenia wykonuje 72 kombinacje: kolejność odpowiedzi, MSI-X lub odpytywanie, potwierdzony lub odrzucony reset oraz dziewięć wyników poleceń. Sprawdza brak lub błędny fence, błąd GPU, krótką odpowiedź, niepoprawny lub powtórzony identyfikator, częściowe zakończenie i timeout. Zapis producenta oraz spóźniona odpowiedź nie mogą spowodować ponownego użycia obrazu DMA po awarii. Czas w próbach błędów transakcji jest symulowany; model nie zastępuje wymuszania takich awarii w QEMU.

Test GPU w QEMU wymaga teraz nie tylko obrazu startowego, lecz także dwóch kolejnych, dokładnie sprawdzanych kolorów konsoli po serii zapisów. `/sys/class/drm/card0/present_count` musi wzrosnąć, a `wait_sleeps` być dodatni. Macierz nadal obejmuje 12 wariantów `packed`, `indirect_desc`, liczby CPU i dostępności MSI-X. **Virgl pozostaje poza wątkiem 2D**: nie wolno dodać snu do jego obecnych ścieżek bez usunięcia oczekiwania spod blokad wywołujących i uporządkowania własności zasobów. Ostatni punkt G2 pozostaje otwarty.

**Walidacja podetapu 2D, 22 grudnia 2026.** Na bazie `8346458`, profil CLI, QEMU 10.0.2, BIOS SeaBIOS/Limine, przeszło 12 wariantów GPU na `q35`: 1 i 4 CPU z MSI-X oraz 4 CPU bez wektorów, każdorazowo `packed=off/on` i `indirect_desc=off/on`. Zrzuty QMP potwierdziły obraz 1920 × 1080 oraz oba zadane kolory po aktualizacji. Liczniki prezentacji wzrastały, a liczba oczekiwań była dodatnia; przy MSI-X wektor wynosił 96 i licznik przerwań rósł, bez wektorów wyniki wynosiły odpowiednio `-19` i 0. Logi i parametry są w `build/cli/q35-*gpu-packed-*-vectors-*`. `make check-host` przeszedł; po dziesięć uruchomień rozszerzonej regresji prezentacji pod ASan/UBSan oraz z `-O2` także zakończyło się poprawnie. Ponowienie testu UEFI zatrzymało się przed budową obrazu i uruchomieniem OVMF z powodu braku `mcopy` z mtools. Nie jest to ponowna walidacja UEFI. Virgl 3D i 70 000 rzeczywistych poleceń GPU nadal nie sprawdzono.

Pełne `make check-kernel`, po dodaniu katalogów narzędzi e2fsprogs i util-linux do `PATH`, zwróciło 0: powyższa macierz GPU, profil live i test procesów na 1 i 4 CPU, zapis i trwałość `/home`, ponawianie błędu zapisu oraz tryb ulotny na ATA/1 CPU i AHCI/4 CPU, a także pełny zestaw partycji GPT/MBR i niejednoznacznych identyfikatorów. `epolltest` i `sharedcheck` nadal mają status `XFAIL`; nie są naprawione przez tę zmianę. Logi COM1 i argumenty QEMU pozostają w `build/cli/*cpu-*.log`, `build/cli/*cpu-*.json` i `build/cli/partitions-*`.

### G3. Własność buforów i kontekstów DRM

[DRM](../kernel/src/drivers/drm.c#L51) przechowuje globalne tablice buforów i zdarzeń, a [wysyłanie poleceń](../kernel/src/drivers/drm.c#L2186) korzysta z kontekstu 1. Dwa niezależne otwarcia urządzenia powinny mieć własne uchwyty, konteksty i kolejki zdarzeń.

- [ ] Powiązać stan klienta z [obiektem otwartego pliku](../kernel/include/fs/vfs.h#L118). `dup`, `fork` i przekazanie deskryptora przez `SCM_RIGHTS` zachowują ten sam obiekt.
- [ ] Zastąpić stałą pulę 64 buforów dynamicznymi obiektami GEM. Zliczać referencje z uchwytów, `mmap`, PRIME, aktywnego obrazu i trwających poleceń. Współdzielić bufor między klientami przez dma-buf.
- [ ] Obsłużyć błędy tworzenia i transferu zasobów. Po zakończeniu ostatniej operacji odłączyć zasób od kontekstu, zwolnić go u hosta i odzyskać strony. Ostatnie zamknięcie klienta zwalnia jego kontekst.

**Odbiór.** Dwa procesy renderują różne obrazy. Jeden eksportuje bufor, zamyka własny uchwyt i kończy pracę. Drugi nadal odczytuje poprawne piksele. Po zamknięciu ostatniej referencji liczba zasobów wraca do wartości początkowej. Powtórzyć próbę z ponad 64 małymi buforami jednocześnie.

### G4. Zakończenia poleceń i synchronizacja

Po G2, G3 i K1 powiązać `EXECBUFFER` z listą użytych buforów i sygnałem zakończenia pracy GPU (fence). Obecnie [VIRTGPU_WAIT](../kernel/src/drivers/drm.c#L2227) sprawdza istnienie uchwytu. [Mesa Virgl](../third_party/mesa/src/gallium/winsys/virgl/drm/virgl_drm_winsys.c#L122) używa `EBUSY` do rozpoznania zajętego zasobu.

- [ ] Śledzić `fence_id` od wysłania komendy do odpowiedzi hosta. Obsłużyć `WAIT_NOWAIT`, oczekiwanie blokujące, błędy i reset urządzenia.
- [ ] Wdrożyć wejściowe i wyjściowe `sync_file`, `poll` oraz synchronizację `syncobj`. Włączyć obsługę deskryptorów fence w [wersji DRM](../kernel/src/drivers/drm.c#L248) po przejściu testów. Następnie dodać osie czasu `syncobj`.

**Odbiór.** Przy celowo opóźnionej komendzie `WAIT_NOWAIT` zwraca `EBUSY`, a `poll` budzi klienta po sygnale. Zależna komenda odczytuje gotowy obraz. Reset kończy oczekiwanie z błędem i pozwala utworzyć nowy kontekst.

### G5. Prezentacja klatek i ustawianie trybów

- [ ] Przełączać źródło obrazu VirtIO przez `SET_SCANOUT` na zgodny zasób i wysyłać `RESOURCE_FLUSH` dla zmienionego obszaru. Zachować kopiowanie dla buforów wymagających konwersji. Mierzyć liczbę kopiowanych bajtów.
- [ ] Powiązać zdarzenie `DRM_EVENT_FLIP_COMPLETE` z zakończeniem prezentacji przez sterownik. Na sprzęcie użyć przerwania VBlank. Dla urządzeń bez takiego sygnału udokumentować źródło czasu i obsłużyć rzeczywiste oczekiwanie na termin.
- [ ] Wdrożyć właściwości obiektów KMS, walidację `TEST_ONLY` i atomowe zatwierdzanie stanu. [Obecny `drm_ioctl_atomic`](../kernel/src/drivers/drm.c#L1270) zwraca sukces bez zmiany stanu. Zgłaszać klientom tylko działające funkcje.
- [ ] Dodać kolejkę kursora, EDID, reakcję na zmianę rozmiaru okna QEMU i kolejne wyjścia obrazu.

**Odbiór.** Naprzemiennie wyświetlić dwa wzorce i sprawdzić kolejność zdarzeń. Błędna konfiguracja i `TEST_ONLY` zachowują poprzedni obraz. Zmiana rozdzielczości z 1280 × 800 na 2560 × 1440 działa bez restartu sesji.

### G6. Mesa, Xorg i SzpontUI

Każdy poziom ma osobny test. Sterownik aplikacji 3D, akceleracja operacji X11 i rysowanie widżetów mogą korzystać z różnych mechanizmów.

| Poziom | Zadanie | Dowód działania |
|---|---|---|
| Mesa i Virgl | Usunąć globalne wymuszenie Crocus z [profile](../userland/skeleton/etc/profile#L17) i [environment](../userland/skeleton/etc/environment#L12). Rozszerzyć [gltriangle](../userland/bin/gltriangle.c#L293) o sprawdzenie renderera, błędów GL i kolorów. | `GL_RENDERER` wskazuje Virgl, licznik zakończonych poleceń 3D rośnie, a tło i środek trójkąta mają oczekiwane kolory. Zapisać też renderer hosta, aby wykryć programową rasteryzację po jego stronie. |
| Xorg | W [startx](../userland/bin/startx.c#L150) wybierać profil Glamor po udanej próbie EGL. Włączyć DRI3 i Present. Oba obecne profile [Xorga](../userland/skeleton/etc/X11/xorg.conf#L44) i [ShadowFB](../userland/skeleton/etc/X11/xorg-sw.conf#L44) ustawiają `AccelMethod` na `none`. | Log Xorga potwierdza Glamor. Dwa okna GLX odświeżają się po zmianach rozmiaru. `XORG_SW=1` nadal uruchamia sesję programową. |
| SzpontUI | Dodać backend EGL/GLES z buforowaniem tekstur i glifów. Zachować [Pixman](../userland/lib/libszpontui/src/Gfx/Painter.cpp) i [MIT-SHM](../userland/lib/libszpontui/src/Platform/X11Backend.cpp#L435) dla trybu programowego. | Przy tym samym przeciąganiu okna i przewijaniu dokumentu porównać medianę i 95. percentyl czasu klatki, użycie CPU i kopiowane bajty. Sprawdzić obraz w skalach 100% i 200%. |

### G7–G8. Intel, Vulkan i Wayland

**G7. Intel Gen9.** Wybrać jeden model testowy i zapisać jego identyfikator PCI. Usunąć [podstawianie identyfikatora Cherryview](../kernel/src/drivers/i915/i915_ioctl.c#L18). Dla Gen9 zbudować Mesa Iris. Dodać odzyskiwanie zakresów [GGTT](../kernel/src/drivers/i915/i915_gtt.c#L49), przestrzenie adresowe PPGTT, konteksty sprzętowe, Execlists, przerwania i rzeczywiste [GEM_WAIT oraz GEM_BUSY](../kernel/src/drivers/i915/i915_gem.c#L215). Najpierw sprawdzić renderowanie poza ekranem i odczyt pikseli. Następnie uruchomić sprzętowe przełączanie buforów, zachowując GOP jako tryb ratunkowy.

**G8. Vulkan i Wayland.** [Konfiguracja Mesa](../mk/third_party.mk#L1835) buduje Crocus, Virgl i Softpipe z wyłączonym Vulkanem. Po G4 dodać zasoby blob, `CONTEXT_INIT` i zestaw możliwości Venus. [Mesa](../third_party/mesa/src/virtio/vulkan/vn_renderer_virtgpu.c#L1505) wymaga też mapowania pamięci hosta w gościu (`HOST_VISIBLE`) lub obsługi `GUEST_VRAM`. Zbudować loader Vulkan i sterownik Venus. Sprawdzić enumerację urządzenia, wysłanie poleceń i piksele wyrenderowanego obrazu. Niezależnie po G5 uruchomić kompozytor Wayland przez GBM/EGL, najpierw z dwoma klientami i obsługą wejścia.

## D. Instalacja na dysku

### D1. Partycje GPT i MBR

- [x] Rozszerzyć [warstwę blokową](../kernel/src/drivers/block.c) o widok partycji. Zapamiętać dysk nadrzędny, początkowy LBA, długość i `PARTUUID`. Współdzielić kolejkę I/O i `flush` z dyskiem nadrzędnym. Uwzględnić zajęte zakresy przy zapisie bezpośrednio na cały dysk.
- [x] Rozpoznawać ochronny MBR, oba nagłówki GPT i CRC32 tablic wpisów. Odrzucać zakresy poza dyskiem i nakładające się partycje. Obsłużyć cztery partycje podstawowe MBR oraz istniejące dyski z Ext2 bez tablicy partycji.
- [x] Publikować partycje w DevFS i [SysFS](../kernel/src/fs/sysfs.c#L436). Rozszerzyć [mount](../userland/bin/mount.c#L38) o `PARTUUID=` dla partycji i `UUID=` dla systemu plików. Przy niejednoznacznym wyniku zgłaszać błąd.

**Odbiór.** Na dyskach z sektorami logicznymi 512 i 4096 B zapisać pierwszy i ostatni blok jednej partycji. Sprawdzić sumę kontrolną sąsiedniej partycji, odrzucenie zapisu poza zakresem, odczyt zapasowej GPT i zachowanie po zamianie kolejności dysków.

### D2. Obraz instalacji UEFI

Zbudować na hoście obraz GPT na podstawie zweryfikowanego drzewa `rootfs`. Zachować właścicieli, prawa, dowiązania i pliki wymagane przez [loader ELF](../kernel/src/fs/elf.c#L642). Wykorzystać [reguły pakowania](../scripts/make_initramfs.py#L130) i profil Ext2 z [generatora dysku domowego](../scripts/make_ext2_disk.py#L58).

| Partycja | Format | Proponowany rozmiar | Zawartość |
|---|---|---|---|
| `sda1` | ESP, FAT32 | 512 MiB | `EFI/BOOT/BOOTX64.EFI`, Limine, jądro, mały initramfs i tryb ratunkowy |
| `sda2` | Ext2, blok 4 KiB | 8–32 GiB | `/`, w tym `/bin/init`, `/lib`, `/etc`, `/usr` i `/var` |
| `sda3` | Ext2, blok 4 KiB | Pozostała przestrzeń w granicach obsługi sterownika | Opcjonalny `/home` z własnym wpisem w `fstab` |

Generator ma sprawdzać [limity Ext2](../kernel/src/fs/ext2.c#L1341), w tym 1024 grupy bloków i [maksymalny rozmiar pliku](../kernel/src/fs/ext2.c#L548). Dla bloku 4 KiB i 32 768 bloków na grupę limit woluminu wynosi 128 GiB. Użyć profilu `-O none,filetype,sparse_super,large_file`. Przed publikacją obrazu sprawdzić GPT, FAT i każdą odmontowaną partycję Ext2.

**Odbiór.** Uruchomić obraz w OVMF bez napędu CD. Limine odczytuje jądro i initramfs z ESP. Narzędzia hosta potwierdzają zawartość partycji systemowej i poprawność identyfikatorów. Ten etap można wykonać przed ukończeniem D1.

**Implementacja i próby.** Dostępne są `make system-image` dla pełnego drzewa oraz `make system-image-cli` dla profilu diagnostycznego. Domyślnie tworzą `build/szpontos-uefi.img` lub `build/cli/szpontos-uefi.img`, ESP 512 MiB i Ext2 8 GiB. Parametry `SYSTEM_IMAGE`, `SYSTEM_ESP_MIB`, `SYSTEM_ROOT_MIB` i `SYSTEM_HOME_MIB` pozwalają wybrać nową ścieżkę i rozmiary; `SYSTEM_HOME_MIB=0` pozostawia `/home` na partycji systemowej. Obrazy są plikami rzadkimi. Dla danych przeznaczonych do zachowania należy wybrać ścieżkę poza `build/`.

```sh
make system-image-cli
make check-uefi
```

Generator wymaga `sgdisk` (gdisk), `mkfs.fat` i `fsck.fat` (dosfstools), `mcopy` (mtools), `readelf` (binutils) oraz `mke2fs` i `e2fsck` z obsługą wejścia tar przez libarchive (sprawdzone z e2fsprogs 1.47.2). Narzędzia muszą być dostępne w `PATH`. Test wymaga również `mtype`, QEMU i OVMF. Wybiera firmware z deskryptorów QEMU albo z pary zmiennych `OVMF_CODE`/`OVMF_VARS`.

[Test UEFI](../scripts/test_uefi.py) sprawdza prawa, właścicieli, dowiązania twarde i symboliczne, bezwzględne ścieżki dowiązań w systemie gościa, zawartość ESP oraz identyfikatory `fstab` i Limine. Odrzuca przekroczone limity, brakujące zależności i istniejący plik wyjściowy. Uruchamia ten sam obraz AHCI dwukrotnie bez CD, na 1 i 4 CPU, z Ext2 jako zapisywalnym `/`. Drugi start zmienia kolejność dysków i weryfikuje pliki oraz program dodany do `/usr`. Logi COM1 i parametry firmware trafiają do `build/cli/uefi-*`. Powłoka ratunkowa używa jednej sesji konsoli, dostępnej również przez COM1.

**Wynik D2 z 16 grudnia 2026.** Ówczesny `make check-uefi` przeszedł na QEMU 10.0.2 z firmware EDK2 wykrytym z deskryptora QEMU. Oba rozruchy ratunkowe z małego obrazu testowego zakończyły się poprawnym wyłączeniem, a suma SHA256 obrazu pozostała bez zmian. `make system-image-cli` utworzył również domyślny obraz z ESP 512 MiB i Ext2 8 GiB, poprawny według `sgdisk --verify`, `fsck.fat -n` i `e2fsck -fn`. Były to próby profilu CLI przed przełączeniem `/` na Ext2; wyniki nowszego testu są w D3 poniżej.

### D3. Przełączenie `/` i czyste zamknięcie

Po D1 i D2 jądro odczytuje [parametry Limine](../limine.h#L84) i udostępnia rzeczywistą linię poleceń w `/proc/cmdline`. Generator wstawia do wpisu Limine unikatowy GUID partycji systemowej.

```ini
/SzpontOS
    protocol: limine
    kernel_path: boot():/boot/szpontos-kernel
    module_path: boot():/boot/initramfs.tar
    cmdline: root=PARTUUID=<GUID-partycji-systemowej> rootfstype=ext2 rw
```

- [x] Wczesny PID 1 z małego initramfs czeka przez ograniczony czas na wskazaną partycję. Montuje ją pod `/newroot` i sprawdza obecność programu startowego oraz wymaganych bibliotek. Niejednoznaczny `PARTUUID` jest odrzucany.
- [x] [VFS](../kernel/src/fs/vfs.c) obsługuje `MS_MOVE` i `pivot_root(2)`. Przenoszone są `/dev`, `/proc`, `/sys`, `/tmp`, `/run` i katalog roboczy. Zmiana przestrzeni nazw jest ograniczona do izolowanego PID 1 przed uruchomieniem usług. Stary initramfs pozostaje pod `/rescue` jako źródło odzyskiwania.
- [x] `execve` programu `/bin/init` z dysku zachowuje PID 1. Błędy i krótkie odczyty segmentów ELF przerywają ładowanie, podobnie jak brak wymaganej biblioteki. Brak partycji, nieczysty Ext2 i nieudany `execve` pozostawiają dostępną powłokę ratunkową.
- [x] Przy wyłączeniu kończone są sesje i odmontowywane woluminy podrzędne. `/` przechodzi w tryb tylko do odczytu pod blokadą woluminu Ext2, po zapisie danych i sprzętowym `flush`. Błąd odmontowania, odczytu tablicy montowań lub synchronizacji korzenia anuluje wyłączenie; można ponowić `poweroff` z trybu konserwacji.

**Odbiór.** Odłączyć ISO, uruchomić system i sprawdzić w `/proc/mounts`, że `/` jest na Ext2. Uruchomić dynamicznie linkowany program dostępny wyłącznie na dysku. Zmienić plik w `/etc`, dodać program w `/usr` i zapisać dokument w `/home`. Po zmianie kolejności dysków i restarcie porównać zawartość, właścicieli i tryby plików. Po wyłączeniu `e2fsck -fn` ma zwrócić 0. Osobno sprawdzić brak partycji, przerwany zapis i błąd `flush` przez QEMU `blkdebug`.

**Zakres testów D3.** `make check-uefi` sprawdza dwa rozruchy z trwałością danych, znacznik czystego Ext2 i `e2fsck -fn`, a także powrót do initramfs po braku partycji, nieczystym superbloku, uszkodzonym `/bin/init`, uszkodzonej `libc.so` oraz błędzie odczytu segmentu ELF. Osobne próby `blkdebug` obejmują błąd `flush` podczas montowania korzenia i po uruchomieniu systemu. W drugiej próbie błąd musi anulować wyłączenie, pozostawić `/` zapisywalny i nieczysty, a po usunięciu usterki ponowne `poweroff` ma zachować dane i czysto zamknąć woluminy. Próba nieczystego superbloku nie zastępuje pełnych testów awarii zasilania przy dowolnym zapisie metadanych.

Próba dodawania programu do `/usr` wykryła i otrzymała poprawkę błędu `cat`, który wcześniej ucinał dane na bajtach NUL. Test porównuje teraz skopiowany ELF bajt po bajcie przez `debugfs` i uruchamia go po restarcie. Testy hostowe sprawdzają także standardowe wejście, łączenie plików oraz błędy odczytu i zapisu `cat`.

**Wynik 22 grudnia 2026.** Pełne `make check-uefi` zakończyło się powodzeniem na QEMU 10.0.2 z EDK2: dwa starty bez ISO na 1 i 4 CPU, trwałość i metadane plików, program dodany do `/usr`, pięć przypadków ratunkowych, błąd montowania po nieudanym `flush` oraz anulowanie i ponowienie wyłączenia. Po poprawnym wyłączeniu i po ponowieniu znaczniki Ext2 były czyste, a `e2fsck -fn` zwrócił 0. `make check-host` przeszedł dla PMM/VMM, PS/2 i `cat`. Wynik dotyczy profilu CLI.

**Obserwacja SMP i poprawka.** Podczas serii prób wystąpiły sporadyczne przekroczenia czasu startu na 4 CPU po komunikacie `Checking and mounting critical local filesystems...`, zarówno z ISO w teście partycji MBR, jak i przy drugim starcie UEFI.

Ponowne `make check-kernel` z 22 grudnia zakończyło się kodem 2 na tym samym etapie startu w próbie `partitions-damaged-512-0` (log: `build/cli/partitions-damaged-512-0.log`). Wcześniejsze próby GPU, trwałego `/home`, ponawiania zapisu i poprawnych partycji GPT/MBR przeszły. Znane błędy `epolltest` i `sharedcheck` nadal są `XFAIL`; pełnego zestawu nie należy oznaczać jako zaliczonego.

Zrzuty QMP z kolejnej serii uchwyciły rodzica w `process_waitpid`, oczekującego na `running_cpu`, i dziecko w `process_exit`, obchodzące tę samą listę wątków. Proces stawał się zombie przed zakończeniem sprzątania, więc rodzic mógł usunąć element listy spod dziecka. Po zmianie `PROCESS_EXITING` nie jest dostępny do zebrania przez `waitpid`; dopiero koniec sprzątania publikuje zombie i budzi rodzica. Ostatni wątek pozostaje planowalny podczas zamykania plików, a rodzic oczekuje na zejście dziecka z CPU przez sen zamiast aktywnej pętli. Przed poprawką serię przerwało zawieszenie w piątym, a następnie w pierwszym rozruchu; po poprawce przeszło 30 kolejnych startów na 4 CPU.

`make check-processes` uruchamia osobną serię: jeden rozruch na 1 CPU i domyślnie 16 na 4 CPU. W pierwszej próbie każdej konfiguracji [processcheck](../scripts/tests/processcheck.c) sprawdza 512 dzieci, wyjście procesu i ostatniego wątku, `SIGKILL`, zamykanie deskryptorów i plików usuniętych z katalogu, statusy `waitpid`, `WNOHANG`, `ECHILD` oraz błędny adres statusu (`EFAULT`). Każde oczekiwanie na gościa ma limit czasu; logi i parametry QEMU trafiają do `build/cli/partitions-process-*`. Sam test procesów należy też do `check-kernel`; `check-processes` dodatkowo powtarza rozruchy.

Próba z otwartymi plikami TmpFS wykryła osobny błąd: `unlink` natychmiast zwalniał węzeł używany przez deskryptor, a zamknięcie procesu kończyło się `#PF` w VFS. Dodano referencje do węzłów TmpFS i przypinanie wyniku wyszukiwania pod blokadą katalogu; VFS rozróżnia teraz węzły z zarządzanym czasem życia (`vfs_managed_node`), niezależnie od tego, czy pochodzą z RAM, czy z dysku. Test sprawdza odczyt i `st_nlink == 0` po usunięciu nazwy, niezależne otwarcia, `dup`, zapis przez dziecko po `fork` oraz ponowne użycie starej nazwy bez zmiany zawartości otwartego wcześniej pliku. Błędny adres statusu `waitpid` jest odrzucany przed zebraniem dziecka, które można następnie odebrać poprawnym wywołaniem.

### D4. Instalator `szpontinstall`

Najpierw zaimplementować instalację tekstową na pustym dysku z obrazu live. Wspólną logikę wykorzystać później w SzpontUI.

- [x] Wyświetlić model, rozmiar i partycje nośnika. W obrazach live CLI i desktop [szpontinstall](../userland/szpontinstall/szpontinstall.c) obsługuje `--list`, `--disk /dev/sda` i `--help`. Odczytuje model ATA/AHCI z `model`, wiąże partycje przez `parent` i przelicza `size` oraz `start` z jednostek 512 B niezależnie od `queue/logical_block_size`. Brak rozpoznanych partycji oznacza nieznaną zawartość dysku.
- [x] Udostępnić wynik skanowania i bieżącą zajętość przez atrybuty tylko do odczytu w `/sys/class/block/<urządzenie>/`.
- [x] Sprawdzać dodatnie liczby dziesiętne, przepełnienie przy przeliczeniu na bajty, wyrównanie do znanego sektora logicznego i granice partycji względem znanego rozmiaru dysku. GPT dopuszcza numery 1–8192 (tablica do 1 MiB, wpis od 128 B) i niezerowy GUID. MBR dopuszcza numery 1–4 i PARTUUID w postaci niezerowej ośmiocyfrowej sygnatury szesnastkowej z końcówką `-01`…`-04` zgodną z numerem wpisu.
- [x] Zaplanować układ GPT bez zapisu: `szpontinstall --dry-run --disk /dev/sda`. Funkcja `plan_layout` korzysta ze zweryfikowanego `device_t`; w tym trybie CLI odczytuje tylko sysfs, bez otwierania urządzeń blokowych.
- [x] Generować ochronny MBR i obie kopie GPT w pamięci podczas `--dry-run`. Testować wynik parserem jądra dla sektorów 512 i 4096 B.
- [x] Zapisać i zweryfikować obie kopie GPT na tymczasowych obrazach testowych 512 B i 4096 B.
- [x] Zapewnić wyłączność zapisu przez `ioctl(fd, SZPONT_BLK_RESERVE, NULL)` z `<linux/szpont_block.h>`. Wymagane są EUID 0 i otwarcie całego zapisywalnego dysku w trybie `O_WRONLY` lub `O_RDWR`. Montowanie nawet tylko do odczytu wyklucza rezerwację (`EBUSY`). Po zakończeniu wcześniejszego I/O rezerwacja blokuje montowania i zapisy z innych otwarć dysku oraz jego partycji. `dup` i `fork` współdzielą uprawnienie do zapisu aż do zwolnienia ostatniej referencji.
- [x] Potwierdzić własność przez `ioctl(fd, SZPONT_BLK_GET_RESERVED_INFO, &info)`. Wynik 0 oznacza, że otwarcie nadal posiada rezerwację. `struct szpont_blk_reserved_info` zawiera trzy pola `uint64_t`: rozmiar sektora logicznego w bajtach (`logical_sector_size`), liczbę sektorów (`sector_count`) i ich iloczyn (`capacity_bytes`), sprawdzony względem długości urządzenia w devfs. Zapytanie nie wymaga sysfs ani ponownego sprawdzania EUID. Niezależne otwarcie lub brak rezerwacji daje `EACCES`, błędny deskryptor lub tryb otwarcia `EBADF`, inny typ pliku `ENOTTY`, dysk tylko do odczytu `EROFS`, partycja lub niespójna geometria `EINVAL`, przekroczenie `INT64_MAX` bajtów `EOVERFLOW`, a błędny bufor `EFAULT`. Błąd nie zwalnia rezerwacji.
- [x] Zapisać i zweryfikować GPT na zarezerwowanym całym dysku przez wewnętrzne API instalatora.
- [x] Udostępnić `szpontinstall --write-gpt --disk /dev/sdX --confirm-erase /dev/sdX`. Obie ścieżki muszą być identyczne. Po sprawdzeniu EUID 0 i `plan_layout` instalator otwiera cel `O_RDWR`, rezerwuje go i ponownie kwalifikuje na podstawie świeżych danych sysfs. Zmiana modelu, stanu tablicy lub geometrii przerywa operację nawet dla poprawnego nowego planu. Po `install_gpt` zapis wykonuje wyłącznie `install_gpt_write_disk`. Instalator zamyka deskryptor także przy błędzie.
- [x] Utworzyć pusty FAT32 na ESP przez wewnętrzne API instalatora.
- [x] Obliczyć geometrię Ext2 i wygenerować w pamięci superbloki, deskryptory grup oraz bitmapy.
- [x] `szpontinstall --prepare-disk --disk /dev/sdX --confirm-erase /dev/sdX` stosuje te same kontrole co `--write-gpt`. Przed pierwszym zapisem GPT oblicza geometrię obu systemów plików, losuje identyfikator woluminu FAT32 i UUID v4 Ext2, generuje komplet metadanych FAT32 w wyzerowanym buforze oraz przydziela bufor roboczy Ext2. Na jednym zarezerwowanym deskryptorze zapisuje i weryfikuje kolejno GPT, FAT32 i Ext2. Po sukcesie lub pierwszym błędzie zwalnia utworzone konteksty i zamyka deskryptor. `make check-partitions` sprawdza dla sektorów 512 i 4096 B brak zapisów oraz niezmieniony rozmiar i SHA-256 obrazu po błędach przygotowania FAT32 i Ext2. Wynik z QEMU kontrolują `sfdisk --verify`, `fsck.fat -n` i `e2fsck -fn`.
- [ ] Umożliwić ponowne odczytanie tablicy bez restartu.
- [ ] Skopiować system z metadanymi, zainstalować Limine na ESP, wygenerować konfigurację rozruchową i `fstab` z identyfikatorami nowej instalacji. Dodać obsługę FAT32 do zapisu i późniejszych aktualizacji ESP.
- [ ] Skonfigurować konto, język, klawiaturę i strefę czasową. Zweryfikować pliki na dysku. Dodać tryb naprawy rozruchu oraz ręczny wybór partycji z możliwością zachowania istniejącego `/home`.

**Plan GPT.** Jak w domyślnym [obrazie UEFI](../scripts/make_system_disk.py) z `mk/iso.mk`, ESP FAT32 (EF00) zajmuje `[1,513)` MiB, a Ext2 (8300) `[513,8705)` MiB, bez osobnego `/home`. Zakresy CLI są prawostronnie otwarte w logicznych LBA. Dla sektora `S` bajtów liczba LBA to `size / (S / 512)` bez reszty. Każda kopia GPT zajmuje nagłówek i 128 wpisów po 128 B, a przed pierwszą leży ochronny MBR. Minimalna pojemność to 8705 MiB plus 33 sektory po 512 B lub 5 po 4096 B. Wolne miejsce za Ext2 nie obejmuje zapasowej GPT ani początkowej luki wyrównania.

**Metadane w pamięci.** [Generator](../userland/szpontinstall/install_gpt.c) zapisuje w jednym buforze kolejno zakresy `[0,usable_start)` i `[usable_end,total)`, bez przerwy między nimi. Potrzeba `3*S + 32768` bajtów. Przed zmianą bufora sprawdza zgodność planu z profilem, pojemność i trzy różne GUID v4 z `getentropy`. Końce zakresów GPT są włączne. Wpisy `SzpontESP` i `SzpontRoot` mają nazwy UTF-16LE. `make check-partitions` sprawdza pola i CRC32 niezależnie w Pythonie, a następnie skanuje obrazy z poprawnymi i uszkodzonymi kopiami przez `kernel/src/drivers/partition.c`.

**Dopuszczenie celu.** [install_gpt_write](../userland/szpontinstall/install_gpt_io.c) wymaga zwykłego pliku o dokładnym rozmiarze `total*S` i wyłącznego dostępu zapewnionego przez wywołującego. `install_gpt_write_disk` wymaga `S_ISBLK` oraz potwierdzenia własności rezerwacji przez `SZPONT_BLK_GET_RESERVED_INFO` na tym samym deskryptorze. Rozmiar sektora, liczba sektorów, pojemność i długość urządzenia muszą odpowiadać planowi. Wywołujący utrzymuje deskryptor i jego flagi przez całą operację oraz zachowuje rezerwację także po błędzie. Obie funkcje wymagają `O_RDWR` bez `O_APPEND`, pojemności do `INT64_MAX` bajtów i zgodności całego bufora metadanych z GPT odtworzoną z planu i trzech GUID-ów.

**Zapis i weryfikacja.** Dla obrazu i zarezerwowanego dysku obowiązuje ta sama kolejność: zapasowa tablica i nagłówek → `fsync` → odczyt i porównanie całej zapasowej tablicy i nagłówka → główna tablica, nagłówek i ochronny MBR → `fsync` → porównanie obu zakresów bajt po bajcie. Krótkie transfery są uzupełniane, `EINTR` ponawiany. `gpt_io_result_t` wskazuje pierwszy błąd. Błąd pierwszego `fsync`, błąd lub brak postępu przy wczesnym odczycie (`GPT_IO_BACKUP_READ`) albo niezgodność danych (`GPT_IO_BACKUP_MISMATCH`) pozostawia zakres `[0, usable_start * sector)` bez zmian. Wcześniejsze zapisy nie są wycofywane.

`make check-partitions` sprawdza sektory 512 i 4096 B na hoście, a w QEMU zapisuje oznaczony jednorazowy dysk AHCI (512 B). Po zakończeniu emulacji Python weryfikuje MBR, obie kopie, CRC i skrót danych poza GPT. `szpontinstall --list` i `--dry-run` nadal nie otwierają urządzeń.

**Ext2 w pamięci.** [API instalatora](../userland/szpontinstall/install_ext2.h) rozdziela walidację domyślnego planu GPT (`install_ext2_geometry`) od obliczeń dla rozmiaru w bajtach (`install_ext2_size`). Partycja musi zawierać całe bloki 4096 B, maksymalnie 1024 grupy po 32768 bloków. Ostatnia grupa może być krótsza, ale musi pomieścić metadane i co najmniej jeden blok danych. Przyjmujemy jeden inode 256 B na 16 KiB, zaokrąglając tablicę w każdej grupie w górę do pełnych bloków. Dla 8192 MiB otrzymujemy 2097152 bloki, 64 grupy i 8192 inode na grupę niezależnie od sektora dysku.

`install_ext2_group` podaje położenia względem początku partycji. `install_ext2_generate` wypełnia bufor o długości `(inode_table - first) * 4096` bajtów. W grupie 0 superblok zaczyna się w bajcie 1024, w grupach 1 oraz będących potęgami 3, 5 lub 7 — w pierwszym bajcie grupy. Po bloku z superblokiem leży pełna tablica deskryptorów. Pozostałe grupy zaczynają się od bitmap. Profil włącza wyłącznie `filetype`, `sparse_super` i `large_file`. Bitmapy i liczniki rezerwują inode 1–10 oraz pierwszy blok danych grupy 0 na katalog `/`. Błąd planu, geometrii, przepełnienie lub za krótki bufor pozostawia wynik generatora bez zmian. Test porównuje układ z obrazami `mke2fs` i raportem `dumpe2fs -g`.

**Pusty Ext2 na obrazie lub dysku.** `install_ext2_write(fd, plan)` sprawdza plan i rozmiar zwykłego pliku całego dysku otwartego `O_RDWR` bez `O_APPEND`. `install_ext2_write_disk(fd, plan)` wymaga tych samych flag oraz wyłącznej rezerwacji całego urządzenia. Przed zapisem rozróżnia niewłaściwy dostęp (`EXT2_INVALID_ACCESS`), brak potwierdzenia rezerwacji (`EXT2_RESERVATION_FAILED`, także dla partycji i niezależnego otwarcia) oraz niezgodność rozmiaru sektora, liczby sektorów lub pojemności (`EXT2_GEOMETRY_MISMATCH`). Działa również przez `dup()` po zamknięciu pierwotnego deskryptora.

Wywołujący odpowiada za zgodność obu kopii GPT z planem. Musi utrzymać rezerwację od weryfikacji GPT przez cały zapis i końcowy odczyt. Biblioteka nie czyta GPT ani nie zwalnia rezerwacji. CLI `szpontinstall --write-gpt` nie formatuje partycji.

Wspólna procedura losuje UUID v4 dla wszystkich kopii superbloku. Używa bufora 64 KiB i osobnych 4096 B na pierwszy blok partycji. Zeruje tablice inode wszystkich 64 grup, ustawia inode 2 (katalog `0755`, dwa dowiązania) i zapisuje wpisy `.` oraz `..` wskazujące na ten inode. Wolne bloki zachowują poprzednią zawartość.

Po pierwszym `fsync` funkcja ponownie generuje i porównuje wszystkie zapisane metadane. Dopiero po zgodnym odczycie zapisuje pierwszy blok z głównym superblokiem, wykonuje drugi `fsync` i sprawdza wszystkie metadane jeszcze raz. Błąd wczesnej weryfikacji pozostawia pierwszy blok bez zmian, ale nie wycofuje wcześniejszych zapisów. `make check-partitions` sprawdza oba rozmiary sektorów, skróty obszarów poza partycją, liczniki grup, `e2fsck -fn`, `debugfs` oraz awarie I/O na obu etapach.

Po błędzie I/O wywołujący musi przerwać instalację i zgłosić możliwy częściowy zapis. Próba na dysku AHCI w QEMU porównuje SHA-256 wszystkich obszarów poza Ext2 (w tym GPT i ESP), po ponownym rozruchu sprawdza montowanie `rw` i operacje na pliku, a po odmontowaniu uruchamia `e2fsck -fn` na wyodrębnionej partycji.

**Pusta ESP.** [Generator FAT32](../userland/szpontinstall/install_fat32.c) przyjmuje zweryfikowany plan GPT i numer seryjny woluminu. `install_fat32_write` obsługuje obraz całego dysku, a `install_fat32_write_disk` wymaga rezerwacji jak przy zapisie GPT. Klaster ma 4096 B (8 sektorów 512 B albo jeden 4096 B). Dwa sektory 4Kn na klaster dałyby po odjęciu metadanych mniej niż wymagane 65 525 klastrów.

Po pierwszym `fsync` obie funkcje porównują z buforem cały zakres od początku drugiego sektora ESP do ostatniego bajtu klastra katalogu głównego. Obejmuje on FSInfo, zapasowy obszar rozruchowy, pozostałe sektory zarezerwowane i obie tablice FAT. Błąd odczytu lub brak postępu (`FAT32_EARLY_READ`) oraz niezgodność danych (`FAT32_EARLY_MISMATCH`) przerywają formatowanie bez zmiany choćby jednego bajtu pierwszego sektora ESP.

Dopiero po udanej weryfikacji generator zapisuje główny sektor rozruchowy z BPB. Po drugim `fsync` sprawdza ponownie wszystkie metadane, tym razem wraz z pierwszym sektorem (`FAT32_READ`, `FAT32_MISMATCH`). Nie ma automatycznego wycofania zmian: nawet przy zachowanym starym BPB pozostałe metadane mogą już należeć do nowego systemu plików, a po rozpoczęciu zapisu BPB również pierwszy sektor może być nadpisany częściowo. Wolne klastry zachowują poprzednią zawartość. Test hostowy sprawdza obie geometrie przez `fsck.fat -n`, `mdir` i zapis oraz odczyt pliku przez `mcopy`.

**`partition_table` (cały dysk).** Wynik skanowania przy rozruchu: `unrecognized` (brak sygnatury MBR), `mbr`, `gpt`, `gpt-degraded` (jedna poprawna kopia, druga nie przeszła walidacji), `rejected` (np. sprzeczne kopie lub kolizja zakresów), `io-error` (błąd odczytu) lub `incomplete` (np. brak pamięci, limit parsera, nieobsługiwane partycje rozszerzone lub niepełna rejestracja). Błąd I/O lub zasobów przy weryfikacji choćby jednej kopii GPT wyklucza zgłoszenie poprawnej lub zdegradowanej GPT.

**`stale` (nieaktualny układ).** Przed przekazaniem sterownikowi zapisu całego sektora lub jego części poza zakresem użytkowym GPT jądro unieważnia wynik skanowania. Dotyczy to ochronnego MBR i obu kopii GPT. Bez poprawnej GPT jądro chroni domyślne obszary instalatora (MBR, nagłówki i po 16 KiB wpisów), uwzględniając granice partycji MBR. Zamontowana partycja blokuje taki zapis. Błąd sterownika może oznaczać częściowy zapis, więc ani błąd, ani zamknięcie rezerwacji nie przywraca zaufania. Stare urządzenia partycji można czytać, ale nie można ich montować ani przez nie zapisywać. Skanowanie i publikacja urządzeń odbywają się przy rozruchu; po zmianie układu należy ponownie uruchomić system.

Plan wymaga całego dysku `rw`, `mounted=0` i znanej, spójnej geometrii o wystarczającej pojemności. Dopuszcza tylko `mbr` i `gpt` z informacją o zastąpieniu tablicy oraz `unrecognized` z ostrzeżeniem o możliwej obecności danych. Pozostałe stany powodują odmowę.

**`mounted` (dysk i partycja).** Każdy odczyt sprawdza pod blokadą rejestru, czy zakres urządzenia przecina zamontowany zakres na tym samym dysku (`1` albo `0`). Montowania `ro` również się liczą. To chwilowy stan, który nie rezerwuje dysku ani nie potwierdza braku danych.

**Diagnostyka.** Bez argumentów program wyświetla listę i pomoc. `unknown` oznacza brak pola, błąd odczytu lub niepoprawną wartość. Model i PARTUUID są opcjonalne. Błędy odczytu i pominięcie niepoprawnej nazwy urządzenia są zgłaszane na stderr. `--disk` dopuszcza wyłącznie urządzenia bez `parent`, `partition`, `start` i `partuuid`, nawet jeśli zawartość któregoś z tych atrybutów jest nieczytelna lub błędna. Osierocone partycje trafiają tylko na pełną listę. Kod `0` oznacza sukces, `1` — odmowę lub błąd operacji, `2` — błędne argumenty. Po rozpoczęciu zapisu komunikat błędu wskazuje etap i możliwość częściowego zapisu. Sukces wymaga weryfikacji obu kopii; systemy plików nie powstają. Osobny test CLI w QEMU sprawdza na jednorazowym obrazie AHCI również stan `stale` i odmowę ponownego zapisu przed restartem.

**Walidacja planu.** `make check-partitions` sprawdza na hoście oba rozmiary sektorów, minimum, brak jednego LBA, granice 64-bitowe oraz zakresy i typy partycji. W QEMU dodatkowy obraz rzadki GPT 8706 MiB pozwala porównać plan przed montowaniem z odmową po zamontowaniu partycji `ro`. SHA256 obejmuje również cały ten obraz.

**Walidacja listy.** `make check-partitions` porównuje SHA256 całych obrazów przed i po diagnostyce w QEMU (AHCI, MBR 48 MiB i GPT 64 MiB), w tym po montowaniu `ro` i odmontowaniu. Sprawdza też uszkodzone GPT. Testy hostowe dla sektorów 512 i 4096 B wymuszają błędy odczytu, alokacji i rejestracji oraz sprawdzają zajętość po odmontowaniu jednej z dwóch partycji. Osobna próba uruchamia instalator z przykładowym drzewem sysfs i sprawdza granice liczb, geometrię, identyfikatory, znaki sterujące, osierocone partycje, brak urządzeń oraz kody zakończenia.

**Odbiór.** Zainstalować system na drugim z dwóch wirtualnych dysków. Sprawdzić sumę kontrolną pierwszego dysku i przeprowadzić pełną próbę D3 na drugim. Powtórzyć instalację z zachowaniem dokumentów użytkownika.

## K. Zdarzenia, pamięć i planista

| Zadanie | Zmiana w jądrze | Test odbiorczy |
|---|---|---|
| K1. Gotowość deskryptorów | Dodać `poll` do [operacji VFS](../kernel/include/fs/vfs.h#L69). W [epoll](../kernel/src/fs/epoll.c#L314) utrzymywać osobno subskrypcje i kolejkę gotowych zdarzeń. Powiązać zgłoszenia z obiektem otwartego pliku. Wykorzystać te same powiadomienia dla `select`, `poll` i `kqueue`. | Jeden zapis daje jedno zgłoszenie ET. Opróżnienie i kolejny zapis między wywołaniami dają następne zdarzenie. Sprawdzić `ONESHOT`, `dup`, ponowne użycie numeru fd i wybudzenie przez `eventfd`. |
| K2. `MAP_SHARED` | Opisać zakresy pamięci procesu przez VMA. Współdzielić strony obiektów anonimowych i TmpFS, wykorzystując doświadczenia z [memfd](../kernel/src/fs/memfd.c). Zachować COW dla prywatnych stron i unieważniać TLB na właściwych CPU. | [sharedcheck](../scripts/tests/sharedcheck.c) zwraca `File=0 private=0 shared=0`. Powtórzyć po zamknięciu fd, częściowym `munmap` i `fork`. |
| K3. Pamięć podręczna stron | Po K2 powiązać dane Ext2 z parą `(i-węzeł, indeks strony)`. Współdzielić strony między zwykłym I/O i `mmap`. Dodać `msync`, zapis zmienionych stron, odzyskiwanie pamięci i ładowanie ELF na żądanie. | `pread` widzi zapis przez mapowanie. Po `msync(MS_SYNC)` i restarcie dane są na dysku. Po `truncate` dostęp do pełnej strony za końcem pliku powoduje `SIGBUS`. Porównać zużycie RAM przez kilka procesów korzystających z tej samej biblioteki. |
| K4. Timery i SMP | Zastąpić skanowanie [śpiących wątków](../kernel/src/sched/sched.c#L286) i [timerfd](../kernel/src/fs/timerfd.c#L55) kolejką terminów. Uzupełnić [statystyki CPU](../kernel/src/fs/procfs.c#L190), dodać affinity i zmierzyć czas oczekiwania na globalną blokadę przed podziałem kolejek między CPU. | Przy 1000 odległych terminach sprawdzany jest najbliższy termin. Na 1, 4 i 8 CPU porównać opóźnienia wybudzania, migracje i czas wykonania tego samego obciążenia wielowątkowego. |

### K1 — operacja VFS i wybudzenia deskryptorów zdarzeń

Dodano `vfs_ops_t.poll(file_descriptor_t *, short)`. Metoda nie śpi, oblicza bieżący stan źródła i respektuje żądaną maskę, w tym `POLLRDNORM` i `POLLWRNORM`. [vfs_poll_node](../kernel/src/syscall/syscall.c) najpierw deleguje do tej metody. [eventfd](../kernel/src/fs/eventfd.c), [timerfd](../kernel/src/fs/timerfd.c) i [signalfd](../kernel/src/fs/signalfd.c) nie są już rozpoznawane po nazwie węzła. Zmiana nazwy w regresji hostowej nie zmienia ich gotowości. Pozostałe urządzenia zachowują dotychczasową ścieżkę do czasu własnej migracji.

Zmiany stanu tych źródeł powiadamiają `vfs_poll_wake`. `poll`, `select` i `epoll` rejestrują oczekiwanie przed sprawdzeniem stanu; dla urządzeń z metodą `poll` nie wymuszają już okresowego wybudzania co 2 ms. Zestaw oczekiwania mieści wszystkie 64 kubełki obecnej tablicy, a listy zbierane przez `poll` i `epoll` obejmują do `MAX_FD` źródeł zamiast pierwszych 16. Kolizje nadal mogą niepotrzebnie wybudzać oczekującego, który musi ponownie sprawdzić stan; nie są źródłem zdarzeń ET.

Odczyty blokujące tych trzech deskryptorów oraz zapis do pełnego `eventfd` rejestrują oczekiwanie **przed** sprawdzeniem warunku. Usunięto okno utraty wybudzenia między odblokowaniem stanu i zapisem na listę oczekujących. Nie śpią pod spinlockiem. Blokady stanu używają `irqsave`, również przy dostępie do timera z kontekstu wątku, aby przerwanie zegara nie zakleszczyło tego samego CPU. `fcntl` może wyłączyć początkowe `NONBLOCK`. Odczyt kopiuje wynik przez `usercopy` przed zużyciem licznika, wygaśnięć lub sygnału; `EFAULT` zachowuje powiadomienie do poprawnego odczytu. Nie ma już awaryjnego kopiowania pod przekazany adres jądra. Przy ostatnim zamknięciu `timerfd` i `signalfd` zwalniają także węzeł anonimowy.

**Testy.** [event_poll_regression.c](../scripts/tests/event_poll_regression.c), uruchamiany przez `make check-host`, wykonuje produkcyjny kod sterowników i kolejek oczekujących. Sprawdza maski i zmiany gotowości, przepełnienie i semafor `eventfd`, okresowe wygaśnięcia, zachowanie po błędzie kopiowania, wycofanie nieudanych alokacji oraz rejestrację wszystkich 64 kubełków. Kontrolowane przeploty sprawdzają nadejście zdarzenia pomiędzy sprawdzeniem pustego źródła i snem, a model planisty odrzuca oczekiwanie z limitem czasu w tych próbach.

[eventpollcheck](../scripts/tests/eventpollcheck.c) wykonuje w gościu 15 kombinacji: trzy rodzaje deskryptorów przez `poll`, `select`, `epoll`, `kqueue` i blokujący `read`. Producent zapisuje licznik lub wysyła zablokowany `SIGUSR1` z opóźnieniem w procesie potomnym; timer wyzwala przerwanie zegara. Dodatkowo `poll`, `select` i `epoll` czekają na ostatni z 80 liczników. Wywołania nie mają wewnętrznego limitu czasu — zewnętrzny nadzór QEMU przerywa zawieszenie. Program należy do profilu CLI i pełnego `check-kernel`. Osobne `make check-events` uruchamia po cztery rozruchy na 1 i 4 CPU oraz dotychczasowe `eventfdtest`, `timerfdtest`, `signalfdtest` i `kqueuetest` w pierwszej próbie każdej konfiguracji.

**Granice podetapu.** Nie zastępuje to kolejki gotowych wpisów `epoll`, źródłowych masek powiadomień ani przypięcia obiektu otwartego pliku podczas równoległego `close`. `kqueue` korzysta z nowej metody do sprawdzania gotowości, ale nadal oczekuje przez własne okresowe sprawdzenia. Semantyka sygnałów prywatnych wątku, `epoll_pwait`, `EPOLLEXCLUSIVE` i ET pozostaje osobnym zadaniem. Znane `XFAIL` dla `epolltest` i `sharedcheck` nie są usunięte.

**Walidacja 22 grudnia 2026.** Drzewo robocze na bazie `8346458`, profil CLI, QEMU 10.0.2, SeaBIOS/Limine, `q35`, 512 MiB RAM, bez dysku i karty sieciowej. `make check-events` zwróciło 0 we wszystkich ośmiu rozruchach na 1 i 4 CPU; logi COM1 i metadane są w `build/cli/partitions-events-*`. `make check-host` oraz po dziesięć uruchomień nowej regresji hostowej pod ASan/UBSan i z `-O2` przeszły. Baza `compile_commands.json` została odświeżona.

Pełne `make check-kernel` również zwróciło 0: 12 prób GPU, profile live z testem procesów i `eventpollcheck` na 1 i 4 CPU, trwałość Ext2 na ATA i AHCI, ponawianie błędu zapisu, tryb ulotny oraz partycje GPT/MBR. Wynik nadal obejmuje dwa jawne `XFAIL` (`epolltest`, `sharedcheck`). W tym podetapie nie powtarzano UEFI ani sesji graficznej; ich wcześniejsze ograniczenia walidacji pozostają aktualne.

## H. Kolejne urządzenia i funkcje

| Zadanie | Pierwszy zakres | Test odbiorczy |
|---|---|---|
| H1. VirtIO Block | Po G2 dodać jedną kolejkę, odczyt, zapis, `flush` i tryb tylko do odczytu. Zarejestrować `/dev/vda`. | Powtórzyć testy D1 i D3 z `virtio-blk-pci`. |
| H2. NVMe | Wykorzystać DMA i MSI-X z G2. Dodać kolejkę administracyjną, wykrywanie przestrzeni nazw, jedną parę kolejek I/O, listy PRP i odzyskiwanie po błędzie. | Uruchomić D3 z `/dev/nvme0n1p2`, sprawdzić transfer przez granicę strony i reset kontrolera. |
| H3. USB Mass Storage | Rozszerzyć [interfejs USB](../kernel/include/drivers/usb.h#L236) o transfery bulk dla xHCI. Dodać BOT, podstawowe komendy SCSI i dynamiczne usuwanie urządzeń z DevFS i SysFS. | Podłączyć pendrive po starcie. Sprawdzić zapis i ponowny odczyt. Odłączenie w trakcie I/O kończy żądania błędem. Osobno powtórzyć rozruch instalatora przez UEFI. |
| H4. Audio | Utworzyć interfejs PCM z buforem cyklicznym, przerwaniami i `poll`. Uruchomić VirtIO Sound w QEMU, następnie Intel HDA na sprzęcie. | Odtworzyć strumień stereo 48 kHz podczas obciążenia grafiki i dysku. Rejestrować przerwy w odtwarzaniu. |

Dalsze prace obejmują NCQ dla AHCI, obsługę extents i dziennika Ext4, swap i ZRAM, VirtIO-FS, IOMMU oraz ograniczenie liczby wybudzeń bezczynnego CPU. Dla laptopów priorytetem jest interpreter AML, odczyt baterii i przywracanie stanu sterowników po uśpieniu. W sieci najpierw sprawdzić retransmisje TCP i kontrolę przeciążenia przy utracie pakietów, następnie rozwijać IPv6, Wi-Fi i Bluetooth. Aktualizacje A/B powinny zachować `/home` i umożliwić rozruch poprzedniej wersji po przerwaniu aktualizacji.

## Jak sprawdzać postępy

Obecne polecenia uruchamiane z katalogu głównego repozytorium obejmują testy jądra, próbę G1 oraz test pulpitu z trwałym profilem.

```sh
make check-kernel
make check-processes
make check-events
make check-partitions-host
make check-partitions
make check-uefi

qemu-system-x86_64 -M q35 -cpu max -m 512M -smp 4 \
    -vga none -device virtio-vga,packed=on -display none \
    -serial stdio -monitor none -nic none -no-reboot \
    -boot d -cdrom build/cli/szpontos.iso

make iso
python3 scripts/test_desktop.py --gpu virtio --persistence
make run-virgl
```

- `make check-host` sprawdza PMM/VMM, PS/2, DMA scatter-gather, wspólne kolejki i transport PCI VirtIO z MSI-X, prezentację 2D, gotowość i wybudzenia deskryptorów zdarzeń oraz `cat`, bez uruchamiania QEMU. Regresje współbieżne wymagają kompilatora hostowego z pthreads i mają zewnętrzny limit czasu.
- `make check-events` uruchamia osobno regresje gotowości `eventfd`, `timerfd` i `signalfd` z nadzorowanymi oczekiwaniami bez limitu czasu i 80 deskryptorami. Nie wymaga e2fsprogs ani dysków testowych. Sam `eventpollcheck` jest też częścią `check-kernel`; osobny cel dodatkowo powtarza rozruchy.
- `make check-kernel` buduje obraz CLI. [Skrypt](../scripts/test_kernel.py#L121) dopuszcza dwa znane błędy jako `XFAIL`. Po K1 i K2 usuwać odpowiedni wyjątek razem z poprawką.
- `make check-partitions-host` (`python3 scripts/test_partitions.py --host-only`) sprawdza parser GPT i MBR, granice partycji, uszkodzone GPT oraz zapis i odczyt plików ESP na tymczasowych obrazach z sektorami 512 i 4096 B. Wymaga kompilatora hostowego z pthreads, `sfdisk` z obsługą `--sector-size`, e2fsprogs, dosfstools i mtools. Nie buduje ISO ani nie uruchamia QEMU.
- `make check-partitions` uruchamia osobno [testy D1](../scripts/test_partitions.py). Są też częścią `check-kernel`. Wymagają kompilatora hostowego z pthreads, QEMU, `sfdisk` z util-linux i e2fsprogs; katalogi tych narzędzi muszą być w `PATH`. Logi COM1, parametry QEMU i wyniki prób hostowych trafiają do `build/cli/partitions-*`.
- `python3 scripts/test_kernel.py build/cli/szpontos.iso --gpu-only` sprawdza oba ustawienia `packed` i `indirect_desc` przez `x-query-virtio`, `x-query-virtio-status` i zrzuty ekranu QMP. Weryfikuje aktualizacje kolorów konsoli oraz liczniki prezentacji, oczekiwań i MSI-X po starcie powłoki, także bez wektorów. Próby są też częścią `check-kernel`.
- [Test pulpitu](../scripts/test_desktop.py#L266) obsługuje obecnie `vga` i `virtio` w 2D. `make run-virgl` może [przełączyć się na 2D](../scripts/run_qemu.sh#L44). Dodać osobny test 3D, który zgłasza brak wymaganego GPU hosta jako pominięcie i kończy się błędem przy nieoczekiwanym rendererze.
- Dla każdego wyniku zapisać rewizję, profil obrazu, wersję QEMU i firmware, liczbę CPU, model dysku, tryb GPU, log COM1 oraz kod wyjścia. Pomiary grafiki porównywać przy tej samej rozdzielczości i tym samym obciążeniu.

## Dokumentacja i kod referencyjny

| Obszar | Materiały |
|---|---|
| VirtIO | [Negocjacja funkcji](https://github.com/oasis-tcs/virtio-spec/blob/master/content.tex#L528), [zakończenia poleceń GPU](https://github.com/oasis-tcs/virtio-spec/blob/master/device-types/gpu/description.tex#L175), [tryby grafiki w QEMU 10.0.2](https://github.com/qemu/qemu/blob/v10.0.2/docs/system/devices/virtio-gpu.rst) |
| DRM w Linuksie 6.12 | [Konteksty](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/virtio/virtgpu_kms.c#L307), [wysyłanie poleceń](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/virtio/virtgpu_submit.c#L473), [obsługa fence](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/virtio/virtgpu_fence.c#L127), [prezentacja](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/virtio/virtgpu_plane.c#L196), [Intel Execlists](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/gt/intel_execlists_submission.c#L63) |
| Rozruch | [Limine v8](https://github.com/limine-bootloader/limine/blob/v8.x/CONFIG.md), [GPT](https://github.com/torvalds/linux/blob/v6.12/block/partitions/efi.c#L581), [PARTUUID](https://github.com/torvalds/linux/blob/v6.12/block/early-lookup.c#L46), [zmiana korzenia z initramfs](https://github.com/torvalds/linux/blob/v6.12/Documentation/filesystems/ramfs-rootfs-initramfs.rst#L120) |
| Sterowniki i pamięć | [DMA](https://github.com/torvalds/linux/blob/v6.12/Documentation/core-api/dma-api-howto.rst), [VirtIO Block](https://github.com/torvalds/linux/blob/v6.12/drivers/block/virtio_blk.c#L351), [NVMe](https://github.com/torvalds/linux/blob/v6.12/drivers/nvme/host/pci.c#L2305), [kolejka epoll](https://github.com/torvalds/linux/blob/v6.12/fs/eventpoll.c#L1308), [pamięć współdzielona](https://github.com/torvalds/linux/blob/v6.12/mm/shmem.c#L5289) |
