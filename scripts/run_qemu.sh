#!/usr/bin/env bash
set -e

ISO_PATH="build/szpontos.iso"
DISK_PATH="${SZPONT_HOME_DISK:-}"
DISPLAY_OPT="cocoa"
EXTRA_FLAGS=()
VGA_FLAGS=("-vga" "std" "-global" "VGA.vgamem_mb=64" "-global" "VGA.xres=2560" "-global" "VGA.yres=1440")
MACHINE_OPT="q35,i8042=on"
ENABLE_USB_KBD=true
SMP_CORES=4

# Detect Host OS
OS_TYPE="$(uname -s)"
if [ "$OS_TYPE" == "Darwin" ]; then
    DISPLAY_OPT="cocoa"
    CPU_TYPE="max"
else
    # Linux / BSD
    DISPLAY_OPT="default"
    # Check for KVM hardware acceleration on Linux
    if [ -w /dev/kvm ]; then
        echo "[*] Włączono sprzętową akcelerację KVM na Linuxie (-enable-kvm -cpu host)"
        EXTRA_FLAGS+=("-enable-kvm")
        CPU_TYPE="host"
    else
        CPU_TYPE="qemu64"
    fi
fi

# Parse arguments
for arg in "$@"; do
    case "$arg" in
        --debug)
            echo "[*] Tryb debugowania GDB włączony (QEMU czeka na porcie localhost:1234)..."
            EXTRA_FLAGS+=("-s" "-S")
            ;;
        --headless|--cli|-nographic)
            DISPLAY_OPT="none"
            ;;
        --virtio)
            VGA_FLAGS=("-vga" "virtio" "-global" "virtio-vga.xres=2560" "-global" "virtio-vga.yres=1440")
            ;;
        --virgl)
            echo "[*] Tryb VirtIO-GPU 3D Virgl: Akceleracja sprzętowa OpenGL (virgl)"
            if qemu-system-x86_64 -device help 2>&1 | grep -q "virtio-vga-gl"; then
                VGA_FLAGS=("-device" "virtio-vga-gl,xres=2560,yres=1440")
                if [ "$OS_TYPE" == "Darwin" ]; then
                    DISPLAY_OPT="cocoa,gl=es"
                else
                    DISPLAY_OPT="default,gl=on"
                fi
            else
                echo "[!] UWAGA: Host QEMU nie obsługuje urządzenia 'virtio-vga-gl' (brak virglrenderer na hoście)."
                echo "[!] Uruchamianie w trybie standardowym VirtIO-VGA 2D."
                VGA_FLAGS=("-vga" "virtio" "-global" "virtio-vga.xres=2560" "-global" "virtio-vga.yres=1440")
            fi
            ;;
        --baremetal-ps2|--ps2)
            echo "[*] Tryb Bare Metal PS/2: Włączono kontroler i8042 PS/2 na płycie Q35"
            MACHINE_OPT="q35,i8042=on"
            ENABLE_USB_KBD=false
            ;;
        --baremetal-ehci|--ehci)
            echo "[*] Tryb Bare Metal EHCI USB 2.0: Włączono kontroler usb-ehci"
            ENABLE_USB_KBD=true
            ;;
        --baremetal-usb|--usb)
            echo "[*] Tryb Bare Metal USB: Wyłączono i8042 (czysty natywny USB xHCI / UEFI)"
            MACHINE_OPT="q35,i8042=off"
            ENABLE_USB_KBD=true
            ;;
        --timing-stress|--realistic-timing)
            echo "[*] Włączono realistyczne zegary i wirtualny licznik instrukcji (-icount shift=auto)"
            EXTRA_FLAGS+=("-icount" "shift=auto,sleep=on" "-rtc" "base=utc,clock=vm")
            ;;
        --smp=*)
            SMP_CORES="${arg#*=}"
            echo "[*] Liczba rdzeni procesora (SMP): $SMP_CORES"
            ;;
        --no-shutdown)
            EXTRA_FLAGS+=("-no-shutdown")
            ;;
        --home-disk=*)
            DISK_PATH="${arg#*=}"
            ;;
        --live)
            DISK_PATH=""
            ;;
        *.iso)
            ISO_PATH="$arg"
            ;;
    esac
done

if [ ! -f "$ISO_PATH" ]; then
    echo "[!] Nie znaleziono obrazu ISO: $ISO_PATH"
    echo "[*] Budowanie obrazu ISO..."
    make iso
fi

QEMU_CMD="qemu-system-x86_64"
if ! command -v $QEMU_CMD >/dev/null 2>&1; then
    if [ -x "/opt/homebrew/bin/qemu-system-x86_64" ]; then
        QEMU_CMD="/opt/homebrew/bin/qemu-system-x86_64"
    elif [ -x "/usr/bin/qemu-system-x86_64" ]; then
        QEMU_CMD="/usr/bin/qemu-system-x86_64"
    else
        echo "[!] Błąd: Nie znaleziono qemu-system-x86_64. Zainstaluj QEMU."
        exit 1
    fi
fi

if [ -n "$DISK_PATH" ]; then
    DISK_PATH="$(python3 -c 'import pathlib, sys; print(pathlib.Path(sys.argv[1]).expanduser().resolve())' "$DISK_PATH")"
    python3 scripts/make_ext2_disk.py --home "$DISK_PATH"
    echo "[*] Trwały /home na dysku $DISK_PATH"
    EXTRA_FLAGS+=("-drive" "file=${DISK_PATH//,/,,},format=raw,if=none,id=disk0,file.locking=on" "-device" "ide-hd,drive=disk0,bus=ide.0")
fi



# Intel E1000 Network Card with User-mode NAT and port forwarding (HTTP & SSH)
HTTP_PORT=8080
while lsof -Pi :${HTTP_PORT} -sTCP:LISTEN -t >/dev/null 2>&1; do
    HTTP_PORT=$((HTTP_PORT + 1))
done

SSH_PORT=2222
while lsof -Pi :${SSH_PORT} -sTCP:LISTEN -t >/dev/null 2>&1; do
    SSH_PORT=$((SSH_PORT + 1))
done

EXTRA_FLAGS+=("-netdev" "user,id=net0,hostfwd=tcp::${HTTP_PORT}-:80,hostfwd=tcp::${SSH_PORT}-:22" "-device" "e1000,netdev=net0")
echo "[*] Forwarding HTTP port: localhost:${HTTP_PORT} -> guest:80"
echo "[*] Forwarding SSH port:  localhost:${SSH_PORT} -> guest:22 (ssh -p ${SSH_PORT} root@localhost)"


# xHCI USB 3.0 & EHCI USB 2.0 Host Controllers with USB HID Devices
EXTRA_FLAGS+=("-device" "qemu-xhci,id=xhci" "-device" "usb-ehci,id=ehci")
if [ "$ENABLE_USB_KBD" = true ]; then
    EXTRA_FLAGS+=("-device" "usb-kbd,bus=xhci.0" "-device" "usb-mouse,bus=xhci.0")
fi


exec $QEMU_CMD \
    -M "$MACHINE_OPT" \
    -cpu "$CPU_TYPE" \
    -smp "$SMP_CORES" \
    -m 1024M \
    "${VGA_FLAGS[@]}" \
    -display "$DISPLAY_OPT" \
    -boot d \
    -cdrom "$ISO_PATH" \
    -chardev stdio,id=console,signal=off -serial chardev:console \
    "${EXTRA_FLAGS[@]}"
