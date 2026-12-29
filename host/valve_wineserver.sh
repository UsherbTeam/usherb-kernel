#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Build selected Valve Wine 11 components for the Usherb guest. The image
# builder never runs the target loader, Windows program or Wine server.
set -euo pipefail
export LC_ALL=C
export GIT_TERMINAL_PROMPT=0 GIT_ASKPASS=/bin/false GIT_ALLOW_PROTOCOL=https
export GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null
unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_CONFIG_COUNT GIT_CONFIG_PARAMETERS
readonly proton=e78e12322b45bb31e95420a98d41e9aa13c2c07f
readonly gdi=${USHERB_WINE_GDI:-0}
[[ $gdi == 0 || $gdi == 1 ]]
# Optional software graphics probes. D3D9 adds WineD3D and bundled vkd3d
# shader compilation to the WGL build. Neither affects the default image.
readonly render=${USHERB_WINE_3D:-0}
[[ $render == 0 || ( $gdi == 1 && ( $render == wgl || $render == d3d9 ) ) ]]
readonly boot=${USHERB_WINE_BOOT:-0}
[[ $boot == 0 || $boot == preloader || ( $boot == prefix && $gdi == 1 ) ]]
readonly session_play=${USHERB_WINE_SESSION_PLAY:-0}
[[ $session_play == 0 || ( $session_play == 1 && $boot == prefix ) ]]
readonly here="$PWD"
readonly target="$here/build/valve-wine"
readonly sources="$here/build/valve-wine-source.tar.gz"
test -f host/valve_wineserver.sh
test "$(uname -m)" = x86_64
mkdir -p build
work=$(mktemp -d "$here/build/.valve-wine.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
cd "$work"
mkdir result source

# A detached SHA-1 object in the pinned Proton tree is the authority for
# Wine. Do not select a moving branch, trust a submodule URL or run hooks.
valve_git() {
    git -c credential.helper= -c http.sslVerify=true -c http.followRedirects=false \
        -c core.hooksPath=/dev/null -c fetch.fsckObjects=true \
        -c protocol.version=2 "$@"
}
valve_fetch() {
    local project=$1 oid=$2
    valve_git init -q "$project"
    valve_git -C "$project" remote add origin "https://github.com/ValveSoftware/$project.git"
    local -a partial=()
    if [[ $project = Proton ]]; then
        partial=(--filter=blob:none)
        valve_git -C "$project" config remote.origin.promisor true
        valve_git -C "$project" config remote.origin.partialclonefilter blob:none
    fi
    # A stalled runner connection can consume the whole build timeout.
    # Retry only the transport, always fetching exactly the same commit.
    local attempt
    for attempt in 1 2 3; do
        if valve_git -c http.lowSpeedLimit=1024 -c http.lowSpeedTime=45 \
            -C "$project" fetch -q --depth=1 "${partial[@]}" \
            --no-tags --no-recurse-submodules origin "$oid"; then
            break
        fi
        if (( attempt == 3 )); then return 1; fi
        printf 'Retrying pinned %s fetch after attempt %d\n' "$project" "$attempt" >&2
        sleep "$((attempt * 2))"
    done
    test "$(valve_git -C "$project" rev-parse 'FETCH_HEAD^{commit}')" = "$oid"
}
valve_fetch Proton "$proton"
read -r mode type wine path < <(valve_git -C Proton ls-tree "$proton" -- wine)
[[ $mode = 160000 && $type = commit && $path = wine && $wine =~ ^[0-9a-f]{40}$ ]]
printf 'Pinned Valve Proton %s -> Wine %s\n' "$proton" "$wine"
valve_fetch wine "$wine"

# makedep scans the entire upstream tree even when building just the core
# modules. Keep the corresponding sources with the installer distribution.
valve_git -C wine checkout -q --detach "$wine"
test "$(valve_git -C wine rev-parse HEAD)" = "$wine"
valve_git -C wine diff-index --exit-code HEAD --
test "$(cat wine/VERSION)" = 'Wine version 11.0'
for file in LICENSE COPYING.LIB AUTHORS nls/l_intl.nls; do
    test -s "wine/$file"
    install -m 0644 "wine/$file" result/
done
# On this guest the only mappable sub-0x68000000 Win64 interval is
# [MAP_START, MAP_END). Wine's no-preloader fallback recursively bisects
# rejected mappings to 64 KiB. Do not spend ~51k syscalls per process on
# kernel/device/heap ranges. Keep both Wine TEB reservations untouched.
# Apply to the private build tree BEFORE archiving corresponding sources.
valve_git -C wine apply - <<'PATCH'
diff --git a/dlls/ntdll/unix/virtual.c b/dlls/ntdll/unix/virtual.c
--- a/dlls/ntdll/unix/virtual.c
+++ b/dlls/ntdll/unix/virtual.c
@@ -882,5 +882,7 @@ static void mmap_init( const struct preload_info *preload_info )
     if (preload_info) return;
     /* if we don't have a preloader, try to reserve the space now */
-    reserve_area( (void *)0x000000010000, (void *)0x000068000000 );
+    /* Usherb x86-64, 2026-12-29: only the 128..180 MiB window in
+     * this range permits fixed reservations (runtime.c native_range). */
+    reserve_area( (void *)0x08000000, (void *)0x0b400000 );
     reserve_area( (void *)0x00007f000000, (void *)0x00007fff0000 );
     reserve_area( (void *)0x7ffffe000000, (void *)0x7fffffff0000 );
@@ -2556,6 +2558,7 @@ static NTSTATUS map_view
     }
     else
     {
-        void *start = address_space_start;
+        /* Usherb x86-64: do not probe the kernel window on each nonfixed view. */
+        void *start = max( address_space_start, (void *)0x08000000 );
         void *end = min( effective_user_space_limit, host_addr_space_limit );
         size_t host_size = ROUND_SIZE( 0, size, host_page_mask );
PATCH
cat >result/SOURCE <<EOF
Components: Valve Wine 11.0 from the Proton 11 gitlink (partial build)
Linux x86_64: wineserver, wine, ntdll.so
Windows x86_64: ntdll, kernelbase, kernel32, apisetschema, msvcrt
Wine NLS data and notices included. This is not a full Proton distribution.
License: GNU LGPL 2.1 or later (see LICENSE, COPYING.LIB and AUTHORS)
Proton: https://github.com/ValveSoftware/Proton/tree/$proton
Wine: https://github.com/ValveSoftware/wine/tree/$wine
Usherb change (2026-12-29): dlls/ntdll/unix/virtual.c, Win64 low reservation and automatic placement bounds.
Build script: host/valve_wineserver.sh
EOF

if [[ $gdi == 1 ]]; then
    echo 'USHERB_WINE_GDI=1, Wine GDI and X11 for isolated Windows games.' >>result/SOURCE
    echo "Graphics: USHERB_WINE_3D=$render (0, wgl, or d3d9 with WineD3D)" >>result/SOURCE
fi

if [[ $boot != 0 ]]; then
    # Match the existing ntdll reservation to the guest x86-64 map.
    # Restrict this edit to the separately enabled preloader experiment.
    valve_git -C wine apply - <<'PATCH'
diff --git a/loader/preloader.c b/loader/preloader.c
--- a/loader/preloader.c
+++ b/loader/preloader.c
@@ -117,9 +117,9 @@ static struct wine_preload_info preload_info[] =
     { (void *)0x7f000000, 0x03000000 },  /* top-down allocations + shared user data + virtual heap */
 #else
-    { (void *)0x000000010000, 0x00100000 },  /* DOS area */
-    { (void *)0x000000110000, 0x67ef0000 },  /* low memory area */
+    /* Usherb x86-64, 2026-12-29: only 128..180 MiB is mappable here. */
+    { (void *)0x08000000, 0x03400000 },
     { (void *)0x00007f000000, 0x00ff0000 },  /* 32-bit top-down allocations + shared user data */
     { (void *)0x7ffffe000000, 0x01ff0000 },  /* top-down allocations + virtual heap */
 #endif
     { 0, 0 },                            /* PE exe range set with WINEPRELOADRESERVE */
     { 0, 0 }                             /* end of list */
PATCH
    echo "Diagnostic build: USHERB_WINE_BOOT=$boot" >>result/SOURCE
    echo 'Usherb change (2026-12-29): loader/preloader.c, Win64 low reservation bounds.' >>result/SOURCE
    if [[ $boot == prefix ]]; then
        echo 'Private Wine bootstrap uses tests/wine_prefix.inf, a directory-only INF.' >>result/SOURCE
    fi
fi

if [[ $boot == prefix ]]; then
    # Build the official Proton helper with the matching Wine headers,
    # import libraries and makedep rules. Leave the Valve sources unchanged.
    mkdir wine/programs/steam
    for name in steam.c Makefile.in; do
        valve_git -C Proton show "$proton:steam_helper/$name" >"wine/programs/steam/$name"
        test "$(valve_git -C Proton rev-parse "$proton:steam_helper/$name")" = \
             "$(valve_git -C Proton hash-object --stdin <"wine/programs/steam/$name")"
    done
    grep -qxF 'WINE_CONFIG_MAKEFILE(programs/start)' wine/configure.ac
    sed -i '/^WINE_CONFIG_MAKEFILE(programs\/start)$/a WINE_CONFIG_MAKEFILE(programs/steam)' wine/configure.ac
    grep -qxF 'WINE_CONFIG_MAKEFILE(programs/steam)' wine/configure.ac
    printf 'Valve Proton steam_helper from commit %s (unmodified).\n' "$proton" >>result/SOURCE
    echo 'Usherb change (2026-12-29): configure.ac registers programs/steam for Win64.' >>result/SOURCE
fi

if [[ $gdi == 1 ]]; then
    echo 'Wine X11 desktop: Valve explorer.exe and AMD64 child loader (no public preloader).' >>result/SOURCE
fi

# Preserve the exact corresponding source, notices and build instructions
# before Autoconf emits any generated files. Never copy .git or credentials.
mkdir -p source/host source/tests source/examples source/vendor/valve-proton
cp "$here/host/"{valve_wineserver.sh,valve_wine.py,proton_runtime.py,proton_play.py,wine_pe_deps.py} source/host/
cp "$here/tests/"{valve_wineserver.c,valve_wine_event.c,valve_wine_pe.c,wine_hello.c,wine_beacon.c,wine_argv.c,wine_gdi.c,wine_folder.c,wine_single.c,xdesktop.py,wine_3d.c,wine_wgl_svga.h,wine_mesa.h,valve_wine_gdi.c,wine_frames.h,wine_reference.py,wine_reference.c,proton_tool.py,proton_play_policy.py} source/tests/
cp "$here/tests/"{game_bundle.py,steam_library.py,beacon_wire.h,beacon_win32.h,beacon_svga.h,beacon_svga.c,beacon_demo.h,beacon_mock.h,beacon_demo.py} source/tests/
cp "$here/fb3d.h" source/
cp "$here/examples/"{proton_entry.c,session_filter.h,proton_steam.py,proton_play.py,play_runtime.h,game_bundle.py,steam_library.py,proton_check.py,x_authority.h,x_private.h,play_tool.h,game_window.h,beacon_demo.py} source/examples/
cp "$here/vendor/valve-proton/"{proton,filelock.py,LICENSE,LICENSE.proton,ORIGIN} source/vendor/valve-proton/
if [[ $boot != 0 ]]; then
    cp "$here/tests/"{valve_wine_boot.c,wine_boot.py,wine_prefix.c,wine_prefix.inf,wine_child.c} source/tests/
fi
cp "$here/desktop.h" source/
cp result/SOURCE source/
tar --exclude=wine/.git -cf - wine source | gzip -1 >source.tar.gz

cd wine
# Follow Valve's Proton Makefile.in and make/rules-wine-requests.mk.
# Both XML inputs are in the pinned Wine tree. Pass them explicitly to
# prevent make_vulkan fetching a newer registry. makedep needs generated
# source and syscall tables even for modules not selected below.
test -s dlls/winevulkan/vk.xml
test -s dlls/winevulkan/video.xml
XDG_CACHE_HOME="$work/cache" python3 dlls/winevulkan/make_vulkan -x vk.xml -X video.xml
perl tools/make_specfiles
perl tools/make_requests
grep -q '^struct cpu_topology_override' include/wine/server_protocol.h
test -s dlls/ntdll/ntsyscalls.h
autoheader
autoconf
# Use Wine's own build rules for the Wine/Unix and NT/PE halves, never the
# runner's Wine installation. x86_64 PE cross compilation is mandatory.
graphics=(--without-x --without-freetype --without-fontconfig)
if [[ $gdi == 1 ]]; then
    # This Valve tree's win32u always uses its GL framebuffer helpers.
    # Compile them even for the GDI-only image.
    # X11 and Wine need system metrics even for an undecorated PE.
    # The guest's fontconfig points at its existing DejaVu fonts.
    graphics=(--with-x --with-opengl --with-freetype --with-fontconfig)
fi
CC=gcc CFLAGS="-O2 -g1 -ffile-prefix-map=$PWD=/usr/src/valve-wine" x86_64_CC=x86_64-w64-mingw32-gcc \
    ./configure --prefix=/usr --libdir=/usr/lib --enable-win64 \
    --enable-archs=x86_64 --disable-tests "${graphics[@]}" \
    --without-vulkan --without-hwloc --without-unwind \
    > ../configure.log 2>&1 || { tail -100 ../configure.log >&2; exit 1; }
dlls=(ntdll kernelbase kernel32 apisetschema msvcrt)
targets=(server/wineserver loader/wine dlls/ntdll/ntdll.so)
extra=()
if [[ $gdi == 1 ]]; then
    grep -q '^#define SONAME_LIBEGL ' include/config.h || { echo "Wine needs EGL for win32u" >&2; exit 1; }
    grep -q '^#define SONAME_LIBFREETYPE ' include/config.h
    grep -q '^#define SONAME_LIBFONTCONFIG ' include/config.h
    # Explorer selects the graphics driver on the game's own X display.
    # Include its delayed imports and the UuidCreate random source as well.
    dlls+=(ucrtbase sechost advapi32 win32u user32 gdi32 imm32 rpcrt4 combase coml2 ole32
           comctl32 shell32 oleaut32 shlwapi shcore cryptbase)
    targets+=(programs/explorer/x86_64-windows/explorer.exe
              dlls/win32u/win32u.so dlls/winex11.drv/winex11.so
              dlls/winex11.drv/x86_64-windows/winex11.drv)
    extra=(win32u.so winex11.so winex11.drv winegditest)
    if [[ $render != 0 ]]; then
        grep -q '^#define SONAME_LIBGL ' include/config.h
        dlls+=(opengl32)
        targets+=(dlls/opengl32/opengl32.so)
        extra+=(opengl32.so)
    fi
    if [[ $render == d3d9 ]]; then
        dlls+=(wined3d d3d9)
    fi
fi
if [[ $boot != 0 ]]; then
    targets+=(loader/wine-preloader)
    extra+=(preloader wineboottest wine_boot.py)
fi
boot_dlls=()
if [[ $boot == prefix ]]; then
    boot_dlls=(setupapi newdev version userenv comdlg32 cabinet wintrust crypt32
               cryptsp bcrypt wininet mpr ws2_32 dnsapi iphlpapi nsi dhcpcsvc
               secur32 netapi32 netutils)
    boot_unix=(ws2_32 dnsapi netapi32 bcrypt crypt32 secur32)
    boot_programs=(wineboot services rundll32 steam)
    for name in "${boot_unix[@]}"; do
        targets+=("dlls/$name/$name.so")
        extra+=("$name.so")
    done
    for name in "${boot_programs[@]}"; do
        targets+=("programs/$name/x86_64-windows/$name.exe")
    done
    extra+=(wine.inf)
fi
for name in "${dlls[@]}" "${boot_dlls[@]}"; do
    targets+=("dlls/$name/x86_64-windows/$name.dll")
done
make -s -j3 "${targets[@]}" > ../make.log 2>&1 || {
    tail -120 ../make.log >&2; exit 1;
}
for program in server/wineserver loader/wine dlls/ntdll/ntdll.so; do
    readelf -hW "$program" | grep -q 'Advanced Micro Devices X86-64'
    install -m 0755 "$program" ../result/
done
for name in "${dlls[@]}"; do
    install -m 0644 "dlls/$name/x86_64-windows/$name.dll" ../result/
done
install -m 0644 nls/{locale,normnfc,c_1252,c_437,c_20127,sortdefault}.nls ../result/

# The two freestanding console programs import only kernel32.
for sample in hello beacon; do
    x86_64-w64-mingw32-gcc -Os -Wall -Wextra -ffreestanding -nostdlib -mconsole \
        -Wl,--no-insert-timestamp,--entry="${sample}_main",--nxcompat,--dynamicbase \
        "$here/tests/wine_${sample}.c" -lkernel32 -o "../result/$sample.exe"
    x86_64-w64-mingw32-objdump -p "../result/$sample.exe" > "../$sample.imports"
    test "$(awk '/DLL Name:/ {print toupper($3)}' "../$sample.imports")" = KERNEL32.DLL
done
# Exercise a real MinGW CRT entry point, in addition to the freestanding
# programs. The test must import Wine's msvcrt and no outside runtime.
x86_64-w64-mingw32-gcc -Os -Wall -Wextra -Werror -municode -mconsole -static \
    -Wl,--no-insert-timestamp,--nxcompat,--dynamicbase \
    "$here/tests/wine_argv.c" -o ../result/argv.exe
x86_64-w64-mingw32-objdump -p ../result/argv.exe > ../argv.imports
test "$(awk '/DLL Name:/ {print toupper($3)}' ../argv.imports | sort -u)" = $'KERNEL32.DLL\nMSVCRT.DLL'
if [[ $gdi == 1 ]]; then
    install -m 0755 dlls/win32u/win32u.so dlls/winex11.drv/winex11.so ../result/
    install -m 0644 dlls/winex11.drv/x86_64-windows/winex11.drv ../result/
    install -m 0644 programs/explorer/x86_64-windows/explorer.exe ../result/
    x86_64-w64-mingw32-gcc -Os -Wall -Wextra -Werror -municode -mconsole -static \
        -Wl,--no-insert-timestamp,--nxcompat,--dynamicbase \
        "$here/tests/wine_gdi.c" -lgdi32 -luser32 -o ../result/gdi.exe
    x86_64-w64-mingw32-gcc -Os -Wall -Wextra -Werror -municode -mconsole -static \
        -Wl,--no-insert-timestamp,--nxcompat,--dynamicbase \
        "$here/tests/wine_folder.c" -lgdi32 -luser32 -o ../result/folder.exe
    x86_64-w64-mingw32-gcc -Os -Wall -Wextra -Werror -municode -mconsole -static \
        -Wl,--no-insert-timestamp,--nxcompat,--dynamicbase \
        "$here/tests/wine_single.c" -lgdi32 -luser32 -o ../result/single.exe
    x86_64-w64-mingw32-objdump -p ../result/gdi.exe > ../gdi.imports
    test "$(awk '/DLL Name:/ {print toupper($3)}' ../gdi.imports | sort -u)" = \
        $'GDI32.DLL\nKERNEL32.DLL\nMSVCRT.DLL\nUSER32.DLL'
    gcc -std=gnu11 -O2 -Wall -Wextra -Werror -fno-pie -no-pie -Wl,--build-id=none \
        "$here/tests/valve_wine_gdi.c" -o ../result/winegditest -lX11 -lXtst
fi
if [[ $render != 0 ]]; then
    install -m 0755 dlls/opengl32/opengl32.so ../result/
    x86_64-w64-mingw32-gcc -Os -Wall -Wextra -Werror -municode -mconsole -static \
        -Wl,--no-insert-timestamp,--nxcompat,--dynamicbase \
        "$here/tests/wine_3d.c" -lopengl32 -lgdi32 -luser32 -o ../result/render.exe
    x86_64-w64-mingw32-objdump -p ../result/render.exe > ../render.imports
    # The 3D test selects d3d9 dynamically after loading the display driver.
    test "$(awk '/DLL Name:/ {print toupper($3)}' ../render.imports | sort -u)" = \
        $'GDI32.DLL\nKERNEL32.DLL\nMSVCRT.DLL\nOPENGL32.DLL\nUSER32.DLL'
fi
if [[ $gdi == 1 ]]; then
    # Record only the desktop's actual dependencies. The optional helper
    # and its private libraries must not influence the public module list.
    python3 -I -B "$here/host/wine_pe_deps.py" --desktop
fi
if [[ $boot != 0 ]]; then
    # The kernel loads a static PIE here. Wine then maps its own loader
    # and ld.so, and rewrites the ELF auxiliary vector before handing off.
    readelf -hW loader/wine-preloader > ../preloader.header
    grep -q 'Type:.*DYN' ../preloader.header
    readelf -lW loader/wine-preloader > ../preloader.programs
    if grep -q 'INTERP' ../preloader.programs; then exit 1; fi
    install -m 0755 loader/wine-preloader ../result/preloader
    gcc -std=gnu11 -O2 -Wall -Wextra -Werror -static -fno-pie -no-pie -Wl,--build-id=none \
        "$here/tests/valve_wine_boot.c" -o ../result/wineboottest
    install -m 0644 "$here/tests/wine_boot.py" ../result/
    python3 -c 'import ast,sys; ast.parse(open(sys.argv[1], encoding="utf-8").read())' ../result/wine_boot.py
fi
if [[ $boot == prefix ]]; then
    for name in "${boot_dlls[@]}"; do
        install -m 0644 "dlls/$name/x86_64-windows/$name.dll" ../result/
    done
    for name in "${boot_unix[@]}"; do
        install -m 0755 "dlls/$name/$name.so" ../result/
    done
    for name in "${boot_programs[@]}"; do
        install -m 0644 "programs/$name/x86_64-windows/$name.exe" ../result/
    done
    install -m 0644 "$here/tests/wine_prefix.inf" ../result/wine.inf
    x86_64-w64-mingw32-gcc -Os -Wall -Wextra -Werror -municode -mconsole -static \
        -Wl,--no-insert-timestamp,--nxcompat,--dynamicbase \
        "$here/tests/wine_child.c" -lkernel32 -o ../result/child.exe
    x86_64-w64-mingw32-gcc -Os -Wall -Wextra -Werror -municode -mconsole -static \
        -Wl,--no-insert-timestamp,--nxcompat,--dynamicbase \
        "$here/tests/wine_prefix.c" -ladvapi32 -o ../result/prefix.exe
    x86_64-w64-mingw32-objdump -p ../result/prefix.exe > ../prefix.imports
    test "$(awk '/DLL Name:/ {print toupper($3)}' ../prefix.imports | sort -u)" = \
        $'ADVAPI32.DLL\nKERNEL32.DLL\nMSVCRT.DLL'
fi
if [[ $boot == prefix ]]; then
    python3 -I -B "$here/host/wine_pe_deps.py"
fi
for module in ../result/*.dll ../result/*.exe; do
    x86_64-w64-mingw32-objdump -f "$module" | grep -q 'file format pei-x86-64'
done

# Use the actual, regenerated protocol structs, with Wine headers isolated
# from the Linux-only supervisor translation unit.
protocol=$(awk '$1 == "#define" && $2 == "SERVER_PROTOCOL_VERSION" {print $3}' include/wine/server_protocol.h)
[[ $protocol =~ ^[1-9][0-9]{0,8}$ ]]
printf 'SERVER_PROTOCOL_VERSION=%s\n' "$protocol" >> ../result/SOURCE
gcc -std=gnu11 -O2 -Wall -fno-pie -Iinclude -D__WINESRC__ -DWINE_UNIX_LIB \
    -c "$here/tests/valve_wine_event.c" -o ../event.o
gcc -std=gnu11 -O2 -Wall -Wextra -fno-pie -no-pie -Wl,--build-id=none \
    -DVALVE_WINE_PROTOCOL="$protocol" "$here/tests/valve_wineserver.c" ../event.o \
    -o ../result/wineservertest
gcc -std=gnu11 -O2 -Wall -Wextra -fno-pie -no-pie -Wl,--build-id=none \
    "$here/tests/valve_wine_pe.c" -o ../result/winepetest
# Enter the game profile before processing a client-supplied loader environment.
gcc -std=gnu11 -O2 -Wall -Wextra -Werror -static -fno-pie -no-pie -Wl,--build-id=none \
    "$here/examples/proton_entry.c" -o ../result/steamproton
cd ../result
if [[ $session_play == 1 ]]; then
    sha256sum gdi.exe folder.exe steam.exe explorer.exe > session-play.sha256
    extra+=(session-play.sha256)
fi
sha256sum wine wineserver winepetest wineservertest steamproton ntdll.so *.dll *.nls *.exe "${extra[@]}" >> SOURCE
cat SOURCE
mkdir -p "$target"
install -m 0644 LICENSE COPYING.LIB AUTHORS SOURCE *.nls *.dll *.exe "$target/"
install -m 0755 wine wineserver winepetest wineservertest steamproton ntdll.so "$target/"
if [[ $gdi == 1 ]]; then
    install -m 0755 win32u.so winex11.so winegditest "$target/"
    install -m 0644 winex11.drv "$target/"
fi
if [[ $render != 0 ]]; then
    install -m 0755 opengl32.so "$target/"
fi
if [[ $boot != 0 ]]; then
    install -m 0755 preloader wineboottest "$target/"
    install -m 0644 wine_boot.py "$target/"
fi
if [[ $boot == prefix ]]; then
    for name in "${boot_unix[@]}"; do install -m 0755 "$name.so" "$target/"; done
    install -m 0644 wine.inf "$target/"
fi
if [[ $session_play == 1 ]]; then install -m 0644 session-play.sha256 "$target/"; fi
install -m 0644 ../source.tar.gz "$sources"
cd "$here"
python3 -I -B tests/steam_library.py
python3 -I -B tests/beacon_demo.py
python3 -B tests/proton_tool.py
if [[ $boot == prefix ]]; then python3 -I -B tests/proton_play_policy.py; fi
