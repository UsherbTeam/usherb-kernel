#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Standalone CI build. Does not install a GL provider on the host.
set -euo pipefail
export LC_ALL=C PATH=/usr/bin:/bin
export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1 GIT_TERMINAL_PROMPT=0
export GIT_ASKPASS=/bin/false GIT_ALLOW_PROTOCOL=https
unset GIT_CONFIG_PARAMETERS GIT_DIR GIT_INDEX_FILE GIT_WORK_TREE GIT_CONFIG_COUNT
unset PYTHONPATH PYTHONHOME LD_PRELOAD LD_LIBRARY_PATH
case "$#:${1:-}" in
    0:) mode=check ;;
    1:--upstream) mode=upstream ;;
    1:--guest) mode=guest ;;
    *) echo 'usage: bash host/mesa_svga.sh [--upstream|--guest]' >&2; exit 2 ;;
esac
test -f host/mesa_svga.sh
root=$PWD
mkdir -p build
work=$(mktemp -d "$root/build/.mesa-svga.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
cd "$work"
# Signed releases aren't inferred from mutable refs. Check the actual
# Git tree out of the pinned, complete commit and verify it before edits.
fetch_source() {
    local path=$1 remote=$2 revision=$3 attempt
    local -a git_cmd=(git -c core.hooksPath=/dev/null -c fetch.fsckObjects=true
                      -c http.followRedirects=false -c http.sslVerify=true
                      -c http.lowSpeedLimit=1024 -c http.lowSpeedTime=45)
    "${git_cmd[@]}" init -q "$path"
    for attempt in 1 2 3; do
        if "${git_cmd[@]}" -C "$path" fetch -q --no-tags --depth=1 \
                "https://github.com/$remote.git" "$revision"; then break; fi
        if [[ $attempt == 3 ]]; then return 1; fi
        sleep "$((attempt * 3))"
    done
    test "$("${git_cmd[@]}" -C "$path" rev-parse 'FETCH_HEAD^{commit}')" = "$revision"
    "${git_cmd[@]}" -C "$path" checkout -q --detach "$revision"
    "${git_cmd[@]}" -C "$path" diff-index --exit-code HEAD --
}
mesa=c10cba7efaa003e11c5c832bb2347e55c619ae7a
meson=082917b40c8416bde925c64d22a2e60b2c059120
fetch_source mesa chaotic-cx/mesa-mirror "$mesa"
fetch_source meson mesonbuild/meson "$meson"
test "$(cat mesa/VERSION)" = 26.0.0
test "$(python3 meson/meson.py --version)" = 1.7.2
echo "Pinned Mesa 26.0.0 $mesa, Meson 1.7.2 $meson"
if [[ $mode != upstream ]]; then
    python3 "$root/host/mesa_svga_prepare.py" mesa
fi

# No GLX, Vulkan, X server, software pipe or software fallback.
python3 meson/meson.py setup out mesa --wrap-mode=nofallback \
    -Dbuildtype=plain -Doptimization=1 -Ddebug=false -Db_ndebug=true \
    -Dplatforms= -Degl=enabled -Degl-native-platform=surfaceless \
    -Dglx=disabled -Dgbm=disabled -Dgles1=disabled -Dgles2=enabled \
    -Dopengl=true -Dglvnd=enabled -Dglvnd-vendor-name=usherb_svga \
    -Dgallium-drivers=svga -Dgallium-va=disabled -Dvulkan-drivers= \
    -Dllvm=disabled -Dlibunwind=disabled -Dbuild-tests=false
build_vendor() {
    ninja -C out -j3 src/egl/libEGL_usherb_svga.so.0.0.0 >ninja.log 2>&1 || {
        tail -n 140 ninja.log >&2
        exit 1
    }
    tail -n 1 ninja.log
}
build_vendor
if [[ $mode == upstream ]]; then
    echo "Unmodified Mesa vendor compiled. No rendering test was run."
    exit 0
fi
# Retain a completely independent guest build. The host model is swapped
# in only after copying the release objects and corresponding source.
mkdir guest
install -m 755 out/src/egl/libEGL_usherb_svga.so.0.0.0 guest/libEGL_usherb_svga.so.0
install -m 755 out/src/gallium/targets/dri/libgallium-usherb-26.0.0.so guest/
readelf -Wd guest/libEGL_usherb_svga.so.0 | grep 'NEEDED.*libgallium-usherb-26.0.0.so'
compile_clients() {
    local -a opts=(-O2 -std=gnu11 -Wall -Wextra -Werror "$root/tests/mesa_es2.c" -lEGL -lm)
    gcc "${opts[@]}" "$@" -lGLESv2 -o mesa-svga-check
    gcc "${opts[@]}" "$@" -DUS_DESKTOP_GL -lOpenGL -o mesa-svga-gl
}
(cd guest && compile_clients)
ldd guest/mesa-svga-check | grep -E 'lib(EGL|GLESv2|GLdispatch)'
if [[ $mode == check ]]; then
    cp "$root/tests/mesa_ioctl.h" mesa/src/gallium/drivers/svga/usherb_io.h
    build_vendor
    compile_clients -DUS_HOST_MODEL
    python3 "$root/tests/mesa_svga.py" "$work/out" "$work/mesa-svga-check" "$work/mesa-svga-gl"
fi
mkdir -p "$root/build/mesa-svga"
install -m 755 guest/* "$root/build/mesa-svga/"
# Include all the upstream notices, unmodified original source, exact
# build tool and local changes. No CI checkout data or test model in guest.
mkdir -p local/{mesa,host,tests}
cp "$root/fb3d.h" "$root/LICENSE" local/
cp "$root/mesa/"* local/mesa/
cp "$root/host/mesa_svga.sh" "$root/host/mesa_svga_prepare.py" local/host/
cp "$root/tests/"{mesa_es2.c,mesa_ioctl.h,mesa_svga.py} local/tests/
git -C mesa archive --prefix=mesa/ "$mesa" >source.tar
git -C meson archive --prefix=meson/ "$meson" >tool.tar
tar -Af source.tar tool.tar
tar -rf source.tar local
gzip -1 <source.tar >"$root/build/mesa-svga-source.tar.gz"
