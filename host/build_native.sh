#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Image-builder entry point for a clean checkout after native_deps.sh.
set -euo pipefail
make -j3 NATIVE_DESKTOP=1 NATIVE_DIAGNOSTICS="${NATIVE_DIAGNOSTICS:-0}" \
    test-display build/usherb.iso build/empty.img build/qpa/libqusherb.so
readelf -Wl build/usherb.elf
for test in pty home resources lock memfd pair wake urandom fdcookie sigchld spawn; do
  gcc -O2 -pthread -Wall -Wextra -fno-pie -no-pie tests/$test.c -o build/${test}test
done
gcc -Os -fno-builtin -mgeneral-regs-only -mno-red-zone -fno-pie -no-pie -Wall -Wextra \
    tests/memops.c -o build/memopstest
g++ -std=c++17 -fPIC -no-pie -O2 tests/kpty.cpp -o build/kptytest \
    -I/usr/include/KF5/KPty -I/usr/include/KF5/KCoreAddons -I/usr/include/KF5 \
    -lKF5Pty -lKF5CoreAddons $(pkg-config --cflags --libs Qt5Core)
python3 host/native_packages.py build/desktop.img
python3 host/home_disk.py build/home.img
python3 host/native_vm.py 6144
