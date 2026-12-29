#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# Used on the disposable Ubuntu 24.04 image builder, never on a user's PC.
set -euo pipefail
sudo dpkg --add-architecture i386
key=$(mktemp)
trap 'rm -f "$key"' EXIT
curl -fsSL --connect-timeout 10 --max-time 45 --retry 3 https://packages.mozilla.org/apt/repo-signing-key.gpg > "$key"
fingerprint=35BAA0B33E9EB396F59CA838C0BA5CE6DC6315A3
test "$(gpg --batch --show-keys --with-colons "$key" | awk -F: '$1=="pub"{nextkey=1} nextkey && $1=="fpr"{print $10; nextkey=0}')" = "$fingerprint"
gpg --dearmor < "$key" | sudo tee /etc/apt/keyrings/usherb-mozilla.gpg >/dev/null
echo 'deb [arch=amd64 signed-by=/etc/apt/keyrings/usherb-mozilla.gpg] https://packages.mozilla.org/apt mozilla main' |
  sudo tee /etc/apt/sources.list.d/usherb-mozilla.list
printf 'Package: firefox\nPin: origin packages.mozilla.org\nPin-Priority: 1001\n' |
  sudo tee /etc/apt/preferences.d/usherb-mozilla
# Only the publishing job builds the source manifest. Disposable
# diagnostics do not run apt-cache showsrc or publish a machine.
case "${GITHUB_JOB:-}" in
  mount-tree|session-checks|valve-wine|firefox-diagnostics|steam-update) ;;
  *) sudo sed -i 's/^Types: deb$/Types: deb deb-src/' /etc/apt/sources.list.d/ubuntu.sources ;;
esac
# A mirror can rotate Packages between the signed Release and index requests.
# APT's per-file retries don't cover that case. Fetch a complete new set of
# signed indexes and require success before installing anything.
bash host/ci_apt_install.sh --index
apt-cache policy firefox
bash host/ci_apt_install.sh build-essential gcc-multilib locales ca-certificates libssl-dev libarchive-dev imagemagick libc6-i386 libc6-dev-i386 pkg-config qtbase5-private-dev qt5-qmake \
  libutempter0 libkf5pty-dev libkf5coreaddons-dev qtbase5-dev qt6-base-dev qt6-qpa-plugins zlib1g-dev libpng-dev libwayland-dev libwayland-bin wayland-protocols \
  xorriso e2fsprogs qemu-system-x86 qemu-utils seabios grub-pc-bin grub-common mtools bash-static curl zstd \
  libfreetype-dev fonts-dejavu-core xkb-data libxkbcommon0 adwaita-icon-theme breeze-icon-theme librsvg2-bin dolphin kate konsole firefox libgtk-3-0t64 libasound2t64 libdbus-glib-1-2 libjson-glib-1.0-0 pciutils pci.ids lsof
# Both ELF classes from the same signed Ubuntu release.
runtime=(libstdc++6 libgcc-s1 libatomic1 zlib1g libx11-6 libxext6 libxfixes3
         libxrandr2 libxi6 libxrender1 libxss1 libxcursor1 libxtst6 libxinerama1
         libxxf86vm1 libxcb1 libdbus-1-3 libgl1 libegl1 libasound2t64 libpulse0
         libfontconfig1 libfreetype6 libudev1 libcurl4t64 libvulkan1 libsdl2-2.0-0
         libice6 libsm6 libx11-xcb1 libxcb-res0 libopenal1 libgtk2.0-0t64
         libglx-mesa0 libegl-mesa0 libgl1-mesa-dri mesa-vulkan-drivers)
# Some i386 packages are no longer published for every Ubuntu release.
# Never substitute a package from another distribution or ELF class.
media=(libnm0 libpipewire-0.3-0t64)
for library in "${media[@]}"; do
  candidate=$(LC_ALL=C apt-cache policy "$library:i386" | awk '/Candidate:/ {print $2}')
  if [[ -n "$candidate" && "$candidate" != '(none)' ]]; then
    media+=("$library:i386")
  else
    echo "::warning::No i386 candidate for $library in this release"
  fi
done
bash host/ci_apt_install.sh \
  gcc-mingw-w64-x86-64 git autoconf flex bison perl coreutils util-linux dbus-bin dbus-daemon libdbus-1-dev libcrypt-dev python3.12 libpython3.12-stdlib bubblewrap findutils diffutils sed grep tar xz-utils gzip bzip2 mesa-utils \
  libxft2 libcap2 libseccomp2 libseccomp-dev libelf1t64 debianutils file "${media[@]}" \
  libibus-1.0-5 xvfb x11-apps xfonts-base libfreetype-dev libfontconfig-dev libegl-dev libgl-dev libgles-dev libvulkan-dev x11-xkb-utils libx11-dev libxext-dev libxtst-dev libxdamage-dev libnss3 libnspr4 libgbm1 libdrm2 \
  libcups2t64 libxcomposite1 libxdamage1 libatspi2.0-0t64 libatk-bridge2.0-0t64 \
  "${runtime[@]}" "${runtime[@]/%/:i386}"
# Build the optional GLVND vendor for the published image and WGL verification.
if [[ ${GITHUB_JOB:-native} == native || ${USHERB_WINE_SVGA:-0} == 1 ]]; then
  bash host/ci_apt_install.sh build-essential ninja-build pkg-config python3-mako python3-yaml \
    python3-packaging python3-ply glslang-tools libglvnd-dev libdrm-dev libexpat1-dev \
    zlib1g-dev libzstd-dev libudev-dev libunwind-dev xauth libxrandr-dev libxxf86vm-dev libx11-xcb-dev \
    libxcb-glx0-dev libxcb-shm0-dev libxcb-dri2-0-dev libxcb-dri3-dev libxcb-present-dev \
    libxcb-sync-dev libxcb-xfixes0-dev libxshmfence-dev libxcb-randr0-dev
fi
test -x /usr/lib/firefox/firefox
dpkg-query -W firefox kate dolphin konsole
