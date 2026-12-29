# SPDX-License-Identifier: GPL-2.0-only
.DELETE_ON_ERROR:
CC := gcc
LD := ld
OBJCOPY := objcopy
QEMU ?= qemu-system-x86_64
DISK ?= data.img
BASH_STATIC ?= /bin/bash-static
CFLAGS := -std=c11 -Os -Wall -Wextra -m64 -mno-red-zone -mgeneral-regs-only \
          -ffreestanding -fno-builtin -fno-stack-protector -fno-pie -fno-pic \
          -fno-asynchronous-unwind-tables -fno-unwind-tables -fcf-protection=none \
          -I. -MMD -MP
ifeq ($(NATIVE_DESKTOP),1)
CPPFLAGS += -DNATIVE_DESKTOP
ifeq ($(SVGA3_EXPERIMENTAL),1)
CPPFLAGS += -DUSHERB_SVGA3_EXPERIMENTAL
endif
ifeq ($(NATIVE_DIAGNOSTICS),1)
CPPFLAGS += -DNATIVE_DIAGNOSTICS -g1
endif
CFLAGS += $(CPPFLAGS)
endif
OBJECTS := build/boot.o build/kernel.o build/string.o build/fs.o build/shell.o \
           build/loader.o build/runtime.o build/vfs.o build/process.o build/packages.o build/applets.o \
           build/ide.o build/rtl8139.o build/e1000.o build/net.o build/bridge.o build/sha256.o build/online.o build/display.o build/svga.o build/framebuffer.o build/input.o

ifeq ($(NATIVE_DESKTOP),1)
OBJECTS += build/home.o
endif

.PHONY: all clean run run-serial test bump-patch
all: build/usherb.iso $(DISK)

build:
	mkdir -p $@

bump-patch:
	python3 host/version.py --bump-patch

build/usherb_version.h: VERSION host/version.py | build
	python3 host/version.py --header > $@

# Switching build modes must rebuild the login policy, kernel and disk.
# Only keep the current stamp so switching back invalidates prior outputs.
MODE_STAMP := build/.mode-$(if $(filter 1,$(NATIVE_DESKTOP)),native,console)-$(if $(filter 1,$(NATIVE_DIAGNOSTICS)),debug,release)$(if $(filter 1,$(SVGA3_EXPERIMENTAL)),-svga3,)
$(MODE_STAMP): | build
	rm -f build/.mode-*
	touch $@

build/kernel.o build/runtime.o: build/usherb_version.h

build/%.o: %.c Makefile | build
	$(CC) $(CFLAGS) -c $< -o $@

build/boot.o: boot.S arch.h Makefile | build
	$(CC) $(CPPFLAGS) -m64 -c $< -o $@

# Separate freestanding ring-3 utility image at a fixed user address.
build/tools.o: user/tools.c Makefile build/usherb_version.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/applets.o: build/tools.o user/tools.ld
	$(LD) -m elf_x86_64 -nostdlib -T user/tools.ld --oformat binary -o build/applets.bin $<
	cd build && $(LD) -m elf_x86_64 -r -b binary -o applets.o applets.bin

build/kernel.elf: $(OBJECTS) link.ld
	$(LD) -m elf_x86_64 -z max-page-size=0x1000 -z noexecstack --build-id=none -nostdlib -T link.ld -o $@ $(OBJECTS)

build/usherb.elf: build/kernel.elf
	$(OBJCOPY) -O elf32-i386 $< $@
	grub-file --is-x86-multiboot $@

# Freestanding Linux-ABI example, executed in user mode.
build/wmtest: examples/wmtest.c examples/wmfont.h Makefile | build
	$(CC) $(CFLAGS) -nostdlib -static -no-pie -Wl,--build-id=none $< -o $@

# Normal Linux userspace ELF linked to the distro's Wayland library.
build/wltest: examples/wltest.c examples/wmfont.h Makefile | build
	$(CC) -std=gnu11 -Os -Wall -Wextra -fno-pie -no-pie -Wl,--build-id=none $< -o $@ -lwayland-client

XDG_XML := /usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml
WLFLAGS := -Os -Wall -Wextra -no-pie -Ibuild -Wl,--build-id=none

build/xdg-shell-%-protocol.h: $(XDG_XML) | build
	wayland-scanner $*-header $< $@

build/xdg-shell-protocol.c: $(XDG_XML) | build
	wayland-scanner private-code $< $@

build/xdg-shell-protocol.o: build/xdg-shell-protocol.c
	$(CC) -Os -fPIC -c $< -o $@

build/wlserver: examples/wlserver.c examples/desktop_surface.h examples/wlgtk.inc build/xdg-shell-server-protocol.h build/xdg-shell-protocol.o Makefile
	$(CC) -std=gnu11 $(WLFLAGS) -fno-pie $< build/xdg-shell-protocol.o -o $@ -lwayland-server

build/xdgtest: examples/xdgtest.c examples/wmfont.h build/xdg-shell-client-protocol.h build/xdg-shell-protocol.o Makefile
	$(CC) -std=gnu11 $(WLFLAGS) -fno-pie $< build/xdg-shell-protocol.o -o $@ -lwayland-client

QT_APPS := qtcalc qtclock qtpaint
QT_CLIENTS := build/qtplot $(addprefix build/,$(QT_APPS))

build/qt6pad: examples/qt6pad.cpp examples/qtwindow.cpp examples/qtwindow.h examples/yde_font.h build/xdg-shell-client-protocol.h build/xdg-shell-protocol.o Makefile
	$(CXX) -std=c++17 $(WLFLAGS) -fPIC -DUSHERB_WIDGETS $< examples/qtwindow.cpp build/xdg-shell-protocol.o -o $@ -lwayland-client $(shell pkg-config --cflags --libs Qt6Widgets)

build/qtcalc build/qtpaint: examples/yde_font.h
$(QT_CLIENTS): build/%: examples/%.cpp examples/qtwindow.cpp examples/qtwindow.h build/xdg-shell-client-protocol.h build/xdg-shell-protocol.o Makefile
	$(CXX) -std=c++17 $(WLFLAGS) -fPIC $< examples/qtwindow.cpp build/xdg-shell-protocol.o -o $@ -lwayland-client $(shell pkg-config --cflags --libs Qt5Gui)

build/wlrun: examples/wlrun.c examples/desktop_surface.h Makefile | build
	$(CC) -std=gnu11 -Os -Wall -Wextra -fno-pie -no-pie -Wl,--build-id=none $< -o $@

build/yde: tests/shift_present.inc examples/game_window.h desktop.h vmmouse.h examples/desktop_surface.h examples/native_windows.h examples/steam_status.h examples/ushell2.h examples/ushell2_wall.h examples/ushell2_icons.h examples/ushell2_launcher.h examples/linuxapps.h online.h examples/yde.c examples/yde_gfx.h examples/yde_font.h Makefile | build
	$(CC) -std=gnu11 -O2 -Wall -Wextra -fno-pie -no-pie -Wl,--build-id=none $(CPPFLAGS) examples/yde.c -o $@ -lpng16 -lz

build/packages.tar: build/yde examples/ushell2.png host/desktop_icons.py host/panel_icons.py host/extra_icons.py \
                    vendor/mozilla/default128.png vendor/mozilla/LICENSE vendor/mozilla/ORIGIN

# Host-side package extraction only, no maintainer scripts.
ifeq ($(GITHUB_ACTIONS),true)
FETCH_BOOT_DEBS = bash "$(CURDIR)/host/ci_apt_install.sh" --deb-download
else
FETCH_BOOT_DEBS = apt-get download
endif
build/packages.tar: build/qt6pad $(QT_CLIENTS) host/linux_apps.py host/linux-apps/catalog.txt host/qt_repo.py build/xdgtest host/qt_runtime.py build/wlrun build/wlserver build/wltest build/wmtest hrghuiet.py user/calc init/1 init/2 init/3 host/boot_image.py host/packages.py host/python_runtime.py host/dependencies.py host/ports.py host/providers.py Makefile | build
	mkdir -p build/debs
	# Hosted runners can have a newer Git installed from a removed PPA.
	# Select the newest indexed amd64 binary, ignoring dpkg-only versions.
	cd build/debs && git_version=$$(LC_ALL=C apt-cache madison git:amd64 | \
	    awk '$$NF == "Packages" && $$(NF-1) == "amd64" { print $$3; exit }') && \
	    test -n "$$git_version" && $(FETCH_BOOT_DEBS) libwayland-client0:amd64 libwayland-server0:amd64 libffi8:amd64 runit:amd64 python3.12-minimal:amd64 \
	    libpython3.12-minimal:amd64 libexpat1:amd64 hello:amd64 busybox-static:amd64 libc6:amd64 \
	    git:amd64="$$git_version" libpcre2-8-0:amd64 zlib1g:amd64
	NATIVE_DESKTOP="$(NATIVE_DESKTOP)" python3 host/boot_image.py $@ build/debs/*.deb

build/usherb.iso: build/usherb.elf boot/grub/grub.cfg $(BASH_STATIC) build/packages.tar
	mkdir -p build/iso/boot/grub
	version=$$(python3 host/version.py) && sed "s/@VERSION@/$$version/g" boot/grub/grub.cfg > build/iso/boot/grub/grub.cfg
	cp VERSION build/iso/boot/
	cp build/usherb.elf build/packages.tar build/iso/boot/
	LC_ALL=C readelf -h "$(BASH_STATIC)" | grep -q 'X86-64'
	! LC_ALL=C readelf -l "$(BASH_STATIC)" | grep -q INTERP
	cp "$(BASH_STATIC)" build/iso/boot/bash
	grub-mkrescue -d /usr/lib/grub/i386-pc -o $@ build/iso

# Never overwrite or clean a persistent disk.
$(DISK):
	sh mkfs.sh "$@"

run: all
	QEMU="$(QEMU)" DISK="$(DISK)" sh run.sh --window

run-serial: all
	QEMU="$(QEMU)" DISK="$(DISK)" sh run.sh

CHECKS := test-version test-boot test-abi test-wayland test-qt test-yde
.PHONY: $(CHECKS)
test: $(CHECKS)
.PHONY: test-display
test-abi: test-display
test-display: | build
	$(CC) -std=c11 -O2 -Wall -Wextra tests/vmmouse.c -o build/vmmouse-test
	./build/vmmouse-test
	$(CC) -std=c11 -O2 -Wall -Wextra tests/display.c -o build/display-test
	./build/display-test
	$(CC) -std=c11 -O2 -Wall -Wextra -DNATIVE_DESKTOP tests/display.c -o build/display-test-native
	./build/display-test-native
	$(CC) -std=c11 -O2 -Wall -Wextra tests/svga3d.c -o build/svga3d-test
	./build/svga3d-test
	bash host/test_svga3.sh
$(CHECKS): test-%: build/usherb.iso
	python3 tests/$*.py

clean:
	rm -rf build

-include $(OBJECTS:.o=.d) build/tools.d build/wmtest.d

# The installer has its own entry path. The regular kernel never links
# the installer code. Build the VMware bundle only on explicit request.
INSTALL_OBJECTS := $(filter-out build/ide.o build/kernel.o,$(OBJECTS)) \
                   build/setup-ide.o build/setup-kernel.o build/setup-installer.o
ifeq ($(NATIVE_DESKTOP),1)
# The Native CD starts an enrollment-only ELF in ring 3 after all disk
# checks. It is appended to the in-memory ext2 source, never installed.
INSTALL_OBJECTS := $(filter-out build/loader.o build/process.o,$(INSTALL_OBJECTS)) \
                   build/setup-loader.o build/setup-process.o
build/setup-loader.o build/setup-process.o: $(MODE_STAMP)
build/enroll: examples/usherb-login.c desktop.h Makefile | build
	$(CC) -std=gnu11 -Os -Wall -Wextra -DUSHERB_ENROLL_ONLY -static -fno-pie -no-pie -s $< -o $@ -lcrypt
	test "$$(stat -c %s $@)" -le 3145728
build/install.iso: build/enroll
endif
-include $(filter build/setup-%.d,$(INSTALL_OBJECTS:.o=.d))

build/setup-%.o: %.c Makefile build/usherb_version.h | build
	$(CC) $(CFLAGS) -DUSHERB_INSTALLER -c $< -o $@

build/setup-ide.o build/setup-kernel.o build/setup-installer.o: $(MODE_STAMP)

build/install64.elf: $(INSTALL_OBJECTS) link.ld
	$(LD) -m elf_x86_64 -z max-page-size=0x1000 -z noexecstack --build-id=none -nostdlib -T link.ld -o $@ $(INSTALL_OBJECTS)

build/install.elf: build/install64.elf
	$(OBJCOPY) -O elf32-i386 $< $@
	grub-file --is-x86-multiboot $@

build/empty.img: mkfs.sh | build
	NATIVE_DESKTOP="$(NATIVE_DESKTOP)" sh mkfs.sh "$@"

build/install.iso: build/install.elf build/empty.img build/usherb.iso boot/grub/installer.cfg
	mkdir -p build/setup/boot/grub
	version=$$(python3 host/version.py) && sed "s/@VERSION@/$$version/g" boot/grub/installer.cfg > build/setup/boot/grub/grub.cfg
	cp build/install.elf build/empty.img build/usherb.iso build/setup/boot/
ifeq ($(NATIVE_DESKTOP),1)
	cat build/enroll >> build/setup/boot/empty.img
endif
	grub-mkrescue -d /usr/lib/grub/i386-pc -o $@ build/setup

.PHONY: vmware test-vmware test-vmnet
vmware: build/install.iso
	python3 host/vmware.py
	cp prepare-vmware.sh prepare-vmware.cmd build/vmware/
	cp build/install.iso VMWARE.md GRAPHICS.md PACKAGES.md LINUX-APPS.md LICENSE examples/YDE-FONTS.txt SHA256-LICENSE.txt vmware-packages.py build/vmware/
	mkdir -p build/vmware/host build/vmware/qt-repo
	cp host/packages.py host/serve.py host/archmirror.py host/dependencies.py host/ports.py host/providers.py host/python_runtime.py host/zstd_stream.py host/vmware.py build/vmware/host/
	cp build/qt-repo/* build/vmware/qt-repo/
	cp host/linux_apps.py build/vmware/host/
	mkdir -p build/vmware/host/linux-apps
	cp host/linux-apps/Dockerfile host/linux-apps/catalog.txt host/linux-apps/desktop.py build/vmware/host/linux-apps/

test-vmnet: vmware
	python3 tests/vmnet.py

test-vmware: vmware
	python3 tests/vmware_prepare.py
	python3 tests/vmware.py

-include build/setup-kernel.d build/setup-ide.d build/setup-installer.d

build/qpa/libqusherb.so: examples/usherb.cpp examples/desktop_surface.h examples/usherb.pro examples/usherb.json | build
	mkdir -p build/qpa
	cd build/qpa && /usr/lib/qt5/bin/qmake ../../examples/usherb.pro && $(MAKE)
	test -s $@

$(OBJECTS) build/tools.o build/yde build/packages.tar build/empty.img: $(MODE_STAMP)
