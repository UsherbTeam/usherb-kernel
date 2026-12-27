#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Image-builder entry point for a clean checkout after native_deps.sh.
set -euo pipefail
make -j3 NATIVE_DESKTOP=1 NATIVE_DIAGNOSTICS="${NATIVE_DIAGNOSTICS:-0}" \
    build/usherb.iso build/empty.img build/qpa/libqusherb.so
readelf -Wl build/usherb.elf
for test in pty home resources lock memfd pair wake urandom; do
  gcc -O2 -pthread -Wall -Wextra -fno-pie -no-pie tests/$test.c -o build/${test}test
done
python3 host/native_packages.py build/desktop.img
python3 host/home_disk.py build/home.img
python3 host/native_vm.py 6144
