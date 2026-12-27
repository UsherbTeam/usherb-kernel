#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Run from the extracted archive, even with spaces in the path.
set -eu
case $0 in
    */*) here=${0%/*} ;;
    *) here=. ;;
esac
CDPATH= cd -P -- "${here:-/}"
window=no
video=std
network=yes
apps=no
qemu=${QEMU:-qemu-system-x86_64}
disk=${DISK:-data.img}
accel=tcg
cpu=qemu64,+rdrand
iso=build/usherb.iso
while [ "$#" -gt 0 ]; do
    case "$1" in
        --window) window=yes ;;
        --linux-apps) window=yes; apps=yes ;;
        --vmware-vga) video=vmware ;;
        --offline) network=no ;;
        --kvm)
            if [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ]; then
                echo "KVM is unavailable. Omit --kvm for software emulation." >&2
                exit 1
            fi
            accel=kvm
            cpu=host ;;
        --sync|--apt|--pacman)
            manager=${1#--}
            shift
            python3 host/packages.py "$manager" "$@"
            break ;;
        *) echo "Usage: sh run.sh [--offline] [--window] [--vmware-vga] [--linux-apps] [--kvm] [--sync | --apt NAME ... | --pacman NAME ...]" >&2
           exit 2 ;;
    esac
    shift
done
if [ "$window" = yes ]; then
    set -- -serial none
else
    set -- -display none -serial stdio
fi
if [ -s build/local.iso ]; then iso=build/local.iso; fi
if ! command -v "$qemu" >/dev/null 2>&1; then
    echo "Install QEMU first, then run: sh run.sh" >&2
    echo "Arch: sudo pacman -S --needed qemu-desktop" >&2
    echo "Debian/Ubuntu: sudo apt install qemu-system-x86 seabios" >&2
    exit 1
fi
if [ ! -s build/usherb.iso ]; then
    echo "Missing build/usherb.iso. Extract the full usherb-bash-x86_64 ZIP or build from source with make." >&2
    exit 1
fi
case $disk in *,*) echo "Commas in disk paths are unsupported." >&2; exit 1 ;; esac
if [ ! -e "$disk" ] && [ ! -L "$disk" ]; then
    if [ ! -f build/empty.img ]; then
        echo "Missing build/empty.img. Extract the full ZIP or run make." >&2
        exit 1
    fi
    # Publish a complete copy only if another launcher did not create it first.
    temp=$(mktemp ./.usherb-data.XXXXXX)
    trap 'rm -f "$temp"' EXIT
    trap 'exit 1' INT TERM HUP
    cp build/empty.img "$temp"
    ln -- "$temp" "$disk"
    rm -f "$temp"
    trap - EXIT INT TERM HUP
fi
if [ -L "$disk" ] || [ ! -f "$disk" ] || [ ! -w "$disk" ] ||
   [ "$(wc -c < "$disk")" -ne 4194304 ]; then
    echo "Expected a writable 4 MiB regular file data.img. Existing disk left untouched." >&2
    exit 1
fi
if ! command -v python3 >/dev/null 2>&1; then
    echo "Install Python 3 to initialize the Usherb package disk." >&2
    exit 1
fi
if [ "$apps" = yes ]; then
    if [ "$network" != yes ]; then
        echo "--linux-apps requires the private host connection. Remove --offline." >&2
        exit 2
    fi
    exec python3 -B vmware-packages.py --qemu-linux-apps "$qemu" \
        -machine pc -vga "$video" -accel "$accel" -cpu "$cpu" -m 2048M -boot order=d \
        -cdrom "$iso" -drive "file=$disk,format=raw,if=ide,index=0" \
        -monitor none -netdev "user,id=nat,net=192.168.76.0/24,host=192.168.76.1,dns=192.168.76.3,dhcpstart=192.168.76.128" \
        -device e1000,netdev=nat "$@"
fi
python3 -B host/serve.py --init
if [ "$network" = yes ]; then
    # guestfwd starts one fixed helper per connection. No listening host port.
    set -- -netdev "user,id=wan,guestfwd=tcp:10.0.2.100:8080-cmd:python3 -B host/serve.py" \
           -device rtl8139,netdev=wan "$@"
else
    set -- -nic none "$@"
fi
echo "Usherb Kernel / GNU Bash. Use halt before closing QEMU. Ctrl+C exits the terminal VM."
exec "$qemu" -machine pc -vga "$video" -accel "$accel" -cpu "$cpu" -m 2048M -boot order=d \
    -cdrom "$iso" -drive "file=$disk,format=raw,if=ide,index=0" \
    -drive file=packages.img,format=raw,if=ide,index=1 \
    -monitor none "$@"
