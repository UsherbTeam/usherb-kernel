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
accel=tcg
iso=build/usherb.iso
while [ "$#" -gt 0 ]; do
    case "$1" in
        --window) window=yes ;;
        --kvm)
            if [ ! -r /dev/kvm ] || [ ! -w /dev/kvm ]; then
                echo "KVM is unavailable. Omit --kvm for software emulation." >&2
                exit 1
            fi
            accel=kvm ;;
        --sync|--apt|--pacman)
            manager=${1#--}
            shift
            python3 host/packages.py "$manager" "$@"
            break ;;
        *) echo "Usage: sh run.sh [--window] [--kvm] [--sync | --apt NAME ... | --pacman NAME ...]" >&2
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
if ! command -v qemu-system-x86_64 >/dev/null 2>&1; then
    echo "Install QEMU first, then run: sh run.sh" >&2
    echo "Arch: sudo pacman -S --needed qemu-desktop" >&2
    echo "Debian/Ubuntu: sudo apt install qemu-system-x86 seabios" >&2
    exit 1
fi
if [ ! -s build/usherb.iso ]; then
    echo "Missing build/usherb.iso. Extract the full usherb-bash-x86_64 ZIP or build from source with make." >&2
    exit 1
fi
if [ ! -e data.img ] && [ ! -L data.img ]; then
    if [ ! -f build/empty.img ]; then
        echo "Missing build/empty.img. Extract the full ZIP or run make." >&2
        exit 1
    fi
    # Publish a complete copy only if another launcher did not create it first.
    temp=$(mktemp ./.usherb-data.XXXXXX)
    trap 'rm -f "$temp"' EXIT
    trap 'exit 1' INT TERM HUP
    cp build/empty.img "$temp"
    ln "$temp" ./data.img
    rm -f "$temp"
    trap - EXIT INT TERM HUP
fi
if [ -L data.img ] || [ ! -f data.img ] || [ ! -w data.img ] ||
   [ "$(wc -c < data.img)" -ne 4194304 ]; then
    echo "Expected a writable 4 MiB regular file data.img. Existing disk left untouched." >&2
    exit 1
fi
echo "Usherb Kernel / GNU Bash. Use halt before closing QEMU. Ctrl+C exits the terminal VM."
exec qemu-system-x86_64 -machine pc -accel "$accel" -m 256M -boot order=d \
    -cdrom "$iso" -drive file=data.img,format=raw,if=ide,index=0 \
    -nic none -monitor none "$@"
