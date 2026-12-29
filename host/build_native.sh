#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Image-builder entry point for a clean checkout after native_deps.sh.
set -euo pipefail
make -j3 NATIVE_DESKTOP=1 NATIVE_DIAGNOSTICS="${NATIVE_DIAGNOSTICS:-0}" \
    test-display build/usherb.iso build/empty.img build/qpa/libqusherb.so ${NATIVE_INSTALL_TARGET:-}
readelf -Wl build/usherb.elf
sha256sum build/usherb.elf
python3 tests/steam_pins.py
python3 -I -B tests/game_bundle.py
gcc -std=c11 -O2 -Wall -Wextra tests/private_queues.c -o build/private-queues-test
./build/private-queues-test
gcc -std=gnu11 -O2 -Wall -Wextra tests/x_focus.c -o build/x-focus-test
./build/x-focus-test
gcc -O2 -Wall -Wextra -fno-pie -no-pie examples/usherb-login.c -o build/usherb-login -lcrypt
gcc -O2 -Wall -Wextra -fno-pie -no-pie examples/desktopbus.c -o build/desktopbus
gcc -O2 -Wall -Wextra -fno-pie -no-pie tests/svga_guest.c -o build/svga-guest
gcc -O2 -Wall -Wextra -fno-pie -no-pie examples/svga-gl.c examples/svga_egl.c -lm -o build/svga-gl
gcc -O2 -Wall -Wextra -fno-pie -no-pie examples/svga-window.c examples/svga_egl.c -lm -o build/svga-window
gcc -O2 -Wall -Wextra -fno-pie -no-pie examples/svga-game.c examples/svga_egl.c -lm -o build/svga-game
gcc -O2 -Wall -Wextra -Werror -fno-pie -no-pie examples/shift-lane.c -o build/shift-lane -lEGL -lGLESv2 -lX11 -lm
gcc -O2 -Wall -Wextra -Werror -fno-pie -no-pie tests/shift_lane_svga.c -o build/shift-lane-svga-test -lEGL -lGLESv2 -lX11 -lm
python3 tests/shift_lane_x11.py
bash host/build_svga_x11.sh
gcc -O2 -Wall -Wextra -Werror -fno-pie -no-pie examples/vkcheck.c -o build/vkcheck -lvulkan -lX11
# Use the i386 runtime SONAME. Only headers from libvulkan-dev:amd64 are needed.
gcc -m32 -O2 -Wall -Wextra -Werror -fPIE -pie examples/vkcheck.c -o build/vkcheck32 \
  -L/usr/lib/i386-linux-gnu -l:libvulkan.so.1 -l:libX11.so.6
gcc -O2 -Wall -Wextra tests/svga_gl.c -lm -o build/svga-gl-test
./build/svga-gl-test
python3 host/steam_audit.py --manifest build/steam.manifest --icon build/steam.png
xflags=()
if [[ ${NATIVE_DIAGNOSTICS:-0} == 1 ]]; then xflags+=(-DNATIVE_DIAGNOSTICS); fi
build_steam_launcher() {
    local output=$1
    shift
    gcc -O2 -Wall -Wextra -fno-pie -no-pie "$@" examples/steam-probe.c -o "$output" -lssl -lcrypto -larchive
    sha256sum "$output"
}
python3 -I -B tests/steam_components.py
build_steam_launcher build/steam-probe "${xflags[@]}"
if [[ ${USHERB_VERIFY_STEAM_LAUNCHER:-0} == 1 ]]; then
    [[ ${NATIVE_DIAGNOSTICS:-0} == 1 ]]
    build_steam_launcher build/steam-probe-release
fi
gcc -O2 -Wall -Wextra -fPIE -pie tests/installed64.c -o build/installed64
if [[ ${USHERB_SLR4_TEST:-0} == 1 ]]; then
  gcc -O2 -Wall -Wextra -DNATIVE_DESKTOP tests/steam_game_home.c -o build/slr4-home
  gcc -O2 -Wall -Wextra -Werror -fno-pie -no-pie -static -DSLR4_SUPERVISOR tests/steam_game_abi.c -o build/slr4-test
  slr4_extra=()
  if [[ ${USHERB_SLR4_PE:-0} == 1 ]]; then
    slr4_extra+=(-DUSHERB_SLR4_PE)
    gcc -O2 -Wall -Wextra -Werror -fno-pie -no-pie -static tests/slr4_proton.c -o build/slr4-proton
    if [[ ${USHERB_SLR4_GDI:-0} == 1 ]]; then
      gcc -O2 -Wall -Wextra -Werror -fno-pie -no-pie tests/slr4_x11.c -o build/slr4-x11 -lX11 -lXtst
    fi
  fi
  gcc -O2 -Wall -Wextra -Werror -fno-pie -no-pie "${slr4_extra[@]}" tests/steam_game_abi.c sha256.c -o build/slr4-abi -ldl
  gcc -m32 -O2 -Wall -Wextra -Werror -fPIE -pie tests/steam_game_abi.c sha256.c -o build/slr4-abi32 -ldl
fi
if [[ ${USHERB_SRT_AUDIT:-0} == 1 ]]; then
  xflags+=(-DUSHERB_SRT_AUDIT)
  if [[ ${NATIVE_DIAGNOSTICS:-0} == 1 && ${USHERB_WINE_TEST:-0} == 1 ]]; then
    gcc -std=gnu11 -O2 -Wall -Wextra -Werror -static -fno-pie -no-pie -Wl,--build-id=none \
        tests/steamrt_pe64.c -o build/steamrt-pe64test
  fi
  gcc -O2 -Wall -Wextra -DNATIVE_DESKTOP tests/steam_home.c -o build/steam-home
  gcc -O2 -Wall -Wextra -Werror -shared -fPIC -nostdlib -Wl,-z,relro,-z,now tests/steam_dso.c -o build/steam-test.so
  gcc -O2 -Wall -Wextra -Werror -fno-pie -no-pie -nostartfiles tests/steam_window.c -o build/steam-window \
    -lX11 $(pkg-config --cflags --libs dbus-1) -Wl,--no-as-needed -l:libdl.so.2
  # The guest test must link to the public libdbus ABI. dbus-send itself
  # uses release-specific private symbols and must keep its matching library.
  if readelf -W --version-info build/steam-window | grep -q LIBDBUS_PRIVATE; then
    echo 'Unexpected private libdbus dependency in steam-window' >&2
    exit 1
  fi
fi
gcc -O2 -Wall -Wextra -fno-pie -no-pie "${xflags[@]}" examples/xsession.c -o build/xsession -lX11 -lXtst -lXdamage -lXfixes -lXext
gcc -O2 -Wall -Wextra -Werror -fno-pie -no-pie tests/guest_interp.c -o build/guest_interp
gcc -O2 -Wall -Wextra -Werror -fno-pie -no-pie -pthread tests/guest_hardlinks.c -o build/guest_hardlinks
gcc -O2 -Wall -Wextra -Werror -fno-pie -no-pie tests/mountns.c -o build/mountns
gcc -O2 -Wall -Wextra -Werror -fno-pie -no-pie tests/lowvm.c -o build/lowvm
gcc -O2 -Wall -Wextra -Werror -fno-pie -no-pie tests/traps.c -o build/traps
gcc -O2 -Wall -Wextra -Werror -fno-pie -no-pie -pthread tests/devshm.c -o build/devshm
gcc -O2 -Wall -Wextra -Werror -pthread -fno-pie -no-pie tests/seccomp.c -lseccomp -o build/filter64
gcc -O2 -Wall -Wextra -Werror -pthread -m32 -fPIE -pie tests/seccomp.c -o build/filter32
gcc -O2 -Wall -Wextra -pthread -fno-pie -no-pie tests/userns.c -o build/userns64
gcc -O2 -Wall -Wextra -pthread -m32 -fPIE -pie tests/userns.c -o build/userns32
gcc -O2 -Wall -Wextra -fno-pie -no-pie tests/capabilities.c -o build/caps64
gcc -O2 -Wall -Wextra -m32 -fPIE -pie tests/capabilities.c -o build/caps32
gcc -O2 -Wall -Wextra -fno-pie -no-pie tests/epollet.c -o build/epollet
gcc -O2 -Wall -Wextra -m32 -fPIE -pie tests/epollet.c -o build/epollet32
./build/epollet
./build/epollet32
for test in pty home guest_script resources lock memfd pair wake urandom fdcookie sigchld signalfd inotify spawn stackattrs; do
  gcc -O2 -pthread -Wall -Wextra -fno-pie -no-pie tests/$test.c -o build/${test}test
done
gcc -Os -fno-builtin -mgeneral-regs-only -mno-red-zone -fno-pie -no-pie -Wall -Wextra \
    tests/memops.c -o build/memopstest
gcc -m32 -O2 -pthread -Wall -Wextra -fPIE -pie tests/stackattrs.c -o build/stackattrs32
for test in clock32 socket32 valve32 signals32 inet32; do
    gcc -m32 -O2 -pthread -Wall -Wextra -fPIE -pie tests/$test.c -o build/$test
done
gcc -m32 -O2 -Wall -Wextra -fPIE -pie -pthread tests/signalfd.c -o build/signalfd32
gcc -m32 -O2 -Wall -Wextra -fPIE -pie -pthread tests/inotify.c -o build/inotify32
gcc -m32 -O2 -Wall -Wextra -fPIE -pie tests/crossmsg.c -o build/crossmsg32
gcc -O2 -Wall -Wextra -fno-pie -no-pie tests/crossmsg.c -o build/crossmsg
gcc -O2 -Wall -Wextra -fno-pie -no-pie tests/shmwindow.c -o build/shmwindow
gcc -std=gnu11 -O2 -Wall -Wextra -pthread -fno-pie -no-pie tests/desktopuser.c sha256.c -o build/desktopuser
gcc -O2 -Wall -Wextra -fno-pie -no-pie tests/webcheck.c -o build/webcheck -lssl -lcrypto
gcc -O2 -Wall -Wextra -fno-pie -no-pie tests/sockscale.c -o build/sockscale
gcc -Os -Wall -Wextra -fno-pie -no-pie -pthread tests/sockopts.c -o build/sockopts
gcc -m32 -Os -Wall -Wextra -fPIE -pie -pthread tests/sockopts.c -o build/sockopts32
gcc -O2 -Wall -Wextra -pthread -fno-pie -no-pie tests/pthreadcancel.c -o build/pthreadcancel
gcc -O2 -Wall -Wextra -pthread -fno-pie -no-pie tests/threadscale.c -o build/threadscale
gcc -O2 -Wall -Wextra -pthread -fno-pie -no-pie tests/sigstack.c -o build/sigstack
as --32 tests/elf32.S -o build/elf32.o
ld -m elf_i386 -nostdlib -static -z noexecstack --build-id=none -o build/elf32test build/elf32.o
python3 tests/elf32.py build/elf32test
for kind in pie exec; do
    case "$kind" in
      pie) flags=(-fPIE -pie) ;;
      exec) flags=(-fno-pie -no-pie) ;;
    esac
    gcc -m32 -O2 -Wall -Wextra -fno-builtin-puts "${flags[@]}" -Wl,--build-id=none \
        tests/elf32dynamic.c -o build/elf32"$kind" -Wl,--no-as-needed \
        -l:libdl.so.2 -l:librt.so.1 -l:libm.so.6 -l:libpthread.so.0
    readelf -Whld build/elf32"$kind" | grep -E 'Class:|Machine:|Type:|interpreter:|NEEDED'
done
gcc -O2 -Wall -Wextra -no-pie -fno-pie tests/elf32check.c -o build/elf32check
gcc -std=gnu11 -Os -Wall -Wextra -fno-pie -no-pie -Ibuild -Wl,--build-id=none \
    tests/wlsession.c build/xdg-shell-protocol.o -lwayland-client -o build/wlsession
g++ -std=c++17 -fPIC -no-pie -O2 tests/kpty.cpp -o build/kptytest \
    -I/usr/include/KF5/KPty -I/usr/include/KF5/KCoreAddons -I/usr/include/KF5 \
    -lKF5Pty -lKF5CoreAddons $(pkg-config --cflags --libs Qt5Core)
# The i386 updater selects en_US.UTF-8 even in a C session. Build a
# matching glibc locale, without copying the runner's shared locale archive.
mkdir -p build/en_US.utf8
localedef --no-archive -i en_US -f UTF-8 build/en_US.utf8
if [[ ${NATIVE_INSTALL_TARGET:-} == build/install.iso ]]; then
    # Ship the same graphics stack that exercises Win32 input and X11
    # presentation in CI. The optional prefix diagnostics stay separate.
    export USHERB_WINE_GDI=${USHERB_WINE_GDI:-1}
    if [[ $USHERB_WINE_GDI == 1 ]]; then
        export USHERB_WINE_3D=${USHERB_WINE_3D:-d3d9}
    fi
    export USHERB_MESA_SVGA=${USHERB_MESA_SVGA:-1}
    if [[ $USHERB_MESA_SVGA == 1 ]]; then
        # Always build this revision. A model binary must never reach the VM.
        timeout 15m bash host/mesa_svga.sh
    fi
    timeout 24m bash host/valve_wineserver.sh
fi
python3 host/native_packages.py build/desktop.img
python3 host/home_disk.py build/home.img
gcc -O2 -Wall -Wextra -DNATIVE_DESKTOP tests/home_map.c -o build/home-map-test
./build/home-map-test build/home.img
python3 host/home_disk.py --m3 build/home-m3.img
./build/home-map-test build/home-m3.img --m3
python3 host/native_vm.py "${NATIVE_RAM_MIB:-8192}"
if [[ ${NATIVE_INSTALL_TARGET:-} == build/install.iso ]]; then
    for vm in build/native build/native-setup; do
        if [[ $USHERB_MESA_SVGA == 1 ]]; then
            cp build/mesa-svga-source.tar.gz "$vm/"
            mkdir "$vm/mesa-svga-notices"
            cp -r build/mesa-svga/{README.md,license.rst,licenses,verified.json,LICENSE} "$vm/mesa-svga-notices/"
        fi
        cp build/valve-wine-source.tar.gz "$vm/"
        mkdir "$vm/valve-wine-notices"
        cp build/valve-wine/{AUTHORS,SOURCE,LICENSE,COPYING.LIB} "$vm/valve-wine-notices/"
    done
fi
