#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
# Optional disposable CI diagnostic. This compiles Valve's unmodified Unix
# wineserver component only. No Wine program is run on the image builder.
set -euo pipefail
export LC_ALL=C
export GIT_TERMINAL_PROMPT=0 GIT_ASKPASS=/bin/false GIT_ALLOW_PROTOCOL=https
export GIT_CONFIG_NOSYSTEM=1 GIT_CONFIG_GLOBAL=/dev/null
unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_CONFIG_COUNT GIT_CONFIG_PARAMETERS
readonly proton=e78e12322b45bb31e95420a98d41e9aa13c2c07f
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
    valve_git -C "$project" config remote.origin.promisor true
    valve_git -C "$project" config remote.origin.partialclonefilter blob:none
    valve_git -C "$project" fetch -q --depth=1 --filter=blob:none \
        --no-tags --no-recurse-submodules origin "$oid"
    test "$(valve_git -C "$project" rev-parse 'FETCH_HEAD^{commit}')" = "$oid"
}
valve_fetch Proton "$proton"
read -r mode type wine path < <(valve_git -C Proton ls-tree "$proton" -- wine)
[[ $mode = 160000 && $type = commit && $path = wine && $wine =~ ^[0-9a-f]{40}$ ]]
printf 'Pinned Valve Proton %s -> Wine %s\n' "$proton" "$wine"
valve_fetch wine "$wine"

# Restrict the checkout to the Unix server sources and configuration inputs.
# No other submodules, Windows components or SDK container are involved.
valve_git -C wine config core.sparseCheckout true
valve_git -C wine config core.sparseCheckoutCone false
cat >wine/.git/info/sparse-checkout <<'PATHS'
/server/
/include/
/tools/config.guess
/tools/config.sub
/tools/make_requests
/tools/install-sh
/aclocal.m4
/configure.ac
/VERSION
/COPYING.LIB
/LICENSE
/AUTHORS
/nls/l_intl.nls
PATHS
valve_git -C wine checkout -q --detach "$wine"
test "$(valve_git -C wine rev-parse HEAD)" = "$wine"
valve_git -C wine diff-index --exit-code HEAD --
test "$(cat wine/VERSION)" = 'Wine version 11.0'
for file in LICENSE COPYING.LIB AUTHORS nls/l_intl.nls; do
    test -s "wine/$file"
    install -m 0644 "wine/$file" result/
done
cat >result/SOURCE <<EOF
Component: unmodified Valve Wine 11.0 wineserver and l_intl.nls (diagnostic only)
License: GNU LGPL 2.1 or later (see LICENSE, COPYING.LIB and AUTHORS)
Proton: https://github.com/ValveSoftware/Proton/tree/$proton
Wine: https://github.com/ValveSoftware/wine/tree/$wine
Build script: host/valve_wineserver.sh
EOF

# Preserve the exact corresponding source, notices and build instructions
# before Autoconf emits any generated files. Never copy .git or credentials.
mkdir source/host source/tests
cp "$here/host/valve_wineserver.sh" source/host/
cp "$here/tests/valve_wineserver.c" source/tests/
cp "$here/desktop.h" source/
cp result/SOURCE source/
tar --exclude=wine/.git -czf source.tar.gz wine source

cd wine
# The Proton fork keeps Autoconf inputs, omitting generated configure and
# config.h.in. Generate its Unix feature definitions without attempting to
# generate the complete Wine Makefile (which needs the Proton graphics SDK).
autoheader
autoconf
./configure --no-create --prefix=/usr --enable-win64 --disable-tests \
    --without-mingw --without-x --without-freetype --without-vulkan \
    > ../configure.log 2>&1 || { tail -100 ../configure.log >&2; exit 1; }
./config.status include/config.h
# Valve's make/rules-wine-requests.mk regenerates all three headers from
# server/protocol.def on top of the checked-in protocol version. The stored
# headers alone predate Proton's CPU topology requests in this revision.
perl tools/make_requests
grep -q '^struct cpu_topology_override' include/wine/server_protocol.h
# Use Valve's source list and Unicode path definitions. The Unix compile
# definitions match tools/makedep.c. This build never substitutes a host Wine.
cat >../component.mk <<'RULES'
bindir = /usr/bin
datadir = /usr/share
RT_LIBS = -lrt
include server/Makefile.in
objects := $(patsubst %.c,server/%.o,$(filter %.c,$(SOURCES)))
server/wineserver: $(objects)
	$(CC) -no-pie -Wl,--build-id=none -o $@ $^ $(UNIX_LIBS) -pthread
server/%.o: server/%.c
	$(CC) -std=gnu11 -O2 -fno-pie -fno-strict-aliasing -pthread -Iserver -Iinclude \
	    -D__WINESRC__ -DWINE_UNIX_LIB $(UNIX_CFLAGS) $($*_EXTRADEFS) -c $< -o $@
RULES
make -s -j2 -f ../component.mk CC=gcc server/wineserver
readelf -hW server/wineserver | grep -q 'Advanced Micro Devices X86-64'
install -m 0755 server/wineserver ../result/
# Compare the actual SCM_RIGHTS handshake to the pinned source's ABI.
protocol=$(awk '$1 == "#define" && $2 == "SERVER_PROTOCOL_VERSION" {print $3}' include/wine/server_protocol.h)
[[ $protocol =~ ^[1-9][0-9]{0,8}$ ]]
printf 'SERVER_PROTOCOL_VERSION=%s\n' "$protocol" >> ../result/SOURCE
gcc -std=gnu11 -O2 -Wall -Wextra -fno-pie -no-pie -Wl,--build-id=none \
    -DVALVE_WINE_PROTOCOL="$protocol" "$here/tests/valve_wineserver.c" -o ../result/wineservertest
cd ../result
sha256sum wineserver l_intl.nls >> SOURCE
cat SOURCE
mkdir -p "$target"
install -m 0644 LICENSE COPYING.LIB AUTHORS SOURCE l_intl.nls "$target/"
install -m 0755 wineserver wineservertest "$target/"
install -m 0644 ../source.tar.gz "$sources"
