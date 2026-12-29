#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Run from the repository root after native_deps.sh.
set -euo pipefail
if [[ $# -gt 1 || ( $# -eq 1 && ${1:-} != --clients-only ) ]]; then
    echo "usage: bash host/build_svga_x11.sh [--clients-only]" >&2
    exit 2
fi
mkdir -p build
python3 - <<'PY'
from pathlib import Path
import hashlib

source = Path("tests/vendor/mesa-demos/es2tri.c").read_bytes()
blob = b"blob %d\0" % len(source) + source
if hashlib.sha1(blob).hexdigest() != "f030a367622f2cfa316bbcec26b506364adc159a":
    raise SystemExit("Unexpected source for Mesa Demos 9.0.0 es2tri")
PY
flags=(-std=gnu11 -O2 -Wall -Wextra -Werror)
gcc "${flags[@]}" -fPIC -DUSHERB_SVGA_X11 -c examples/svga_egl.c -o build/svga_egl_x11.o
ar rcs build/libusherb-svga-x11.a build/svga_egl_x11.o
# The upstream X window helper accepts unused x and y arguments.
client=("${flags[@]}" -Wno-unused-parameter -fno-pie -no-pie)
gcc "${client[@]}" tests/vendor/mesa-demos/es2tri.c build/libusherb-svga-x11.a \
    -o build/svga-es2tri -lX11 -lm
gcc "${client[@]}" tests/svga_es2check.c build/libusherb-svga-x11.a \
    -o build/svga-es2check -lX11 -lm
for app in build/svga-es2tri build/svga-es2check; do
    if readelf -Wd "$app" | grep -E 'NEEDED.*lib(EGL|GL|GLES)'; then
        echo "Unexpected second GL implementation in $app" >&2
        exit 1
    fi
done
if [[ ${1:-} == --clients-only ]]; then exit 0; fi
gcc "${client[@]}" -DUSHERB_MESA_REFERENCE tests/svga_es2check.c \
    -o build/svga-es2-reference -lEGL -lGLESv2 -lX11 -lm
gcc "${client[@]}" -DUSHERB_MOCK_IOCTL tests/svga_es2check.c tests/svga_x11_ioctl.c \
    -o build/svga-es2-mock -lX11 -lm
gcc "${flags[@]}" -fno-pie -no-pie tests/beacon_svga.c -o build/beacon-svga-test -lX11 -lXtst
python3 tests/svga_es2test.py
